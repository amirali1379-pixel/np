/*
 * windivert_np_cake.c
 *
 * NP-side CAKE — Common Applications Kept Enhanced
 *
 * ★ این ماژول مستقل از QoS Engine (WqeProcessBridge) کار می‌کنه.
 *   هیچ اطلاعاتی به QoS نمی‌فرسته و از QoS چیزی دریافت نمی‌کنه.
 *   فقط از BBR (BtlBw) و Bufferbloat (severity) استفاده می‌کنه.
 *
 * این فایل اصلی CAKE هست که COBALT (فایل cobalt.c) و DRR++
 * (فایل drr.c) رو به هم وصل می‌کنه. مثل یه orchestrator عمل می‌کنه:
 *   1. پکت رو enqueue می‌کنه (با ACK filter + overhead + tin)
 *   2. host/flow رو پیدا یا ایجاد می‌کنه
 *   3. COBALT رو روی هر flow اجرا می‌کنه
 *   4. در dequeue، DRR++ رو بین tins/hosts/flows اجرا می‌کنه
 *   5. deficit-mode shaper برای pacing
 *
 * Pipeline:
 *   WdnpCakeProcess()  → enqueue + ack filter + COBALT + tin assignment
 *   WdnpCakeDequeue()  → DRR++ + tin priority + deficit-mode pacing
 *   WdnpCakeTick()     → perturbation + flow expire + autorate + BB sync
 *
 * Packet ownership: CAKE copies each accepted packet and owns that copy until dequeue/drop.
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_cake.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* SECTION 1: CAKE state (opaque struct)                       */
/* ============================================================ */

struct WDNP_CAKE_S {
    /* ─── Config (runtime copy) ─── */
    WDNP_CAKE_CONFIG  Cfg;

    /* ─── Sizing ─── */
    UINT32            FlowSlots;       /* power of 2 */
    UINT32            FlowSlotMask;
    UINT32            HostSlots;       /* power of 2 */
    UINT32            HostSlotMask;

    /* ─── Tables ─── */
    WDNP_CAKE_FLOW   *Flows;
    WDNP_CAKE_HOST   *Hosts;
    WDNP_CAKE_TIN     Tins[WDNP_CAKE_TINS];

    /* ─── Perturbation ─── */
    UINT32            PerturbSeed;
    UINT32            Perturb;
    UINT64            LastPerturbMs;

    /* ─── Deficit-mode shaper ─── */
    WDNP_CAKE_SHAPER  Shaper;

    /* ─── Autorate-ingress ─── */
    WDNP_CAKE_AUTORATE Autorate;

    /* ★ Auto-calibration state */
    WDNP_CAKE_AUTOCAL AutoCal;

    /* ─── ACK filter budget ─── */
    UINT32            AckBudgetRemaining;
    UINT64            AckWindowStartMs;

    /* ─── Memory tracking ─── */
    UINT64            MemUsageBytes;
    UINT64            MemLimitBytes;

    /* ─── Cumulative stats ─── */
    UINT64            TotalEnqueued;
    UINT64            TotalDequeued;
    UINT64            TotalDropped;
    UINT64            TotalMarked;
    UINT64            TotalPaced;
    UINT64            TotalAcksSeen;
    UINT64            TotalAcksFiltered;
    UINT64            GameBytesTx;
    UINT64            GameBytesRx;
    UINT32            TotalDscpWash;
    UINT32            ActiveFlowCount;
    UINT32            ActiveHostCount;
    UINT32            SparseFlowCount;
    UINT32            BulkFlowCount;

    /* ─── Bufferbloat severity (from sibling) ─── */
    UINT8             BufferbloatSeverity;
    UINT64            BbrBtlBwBps;

    /* ─── Last tick time ─── */
    UINT64            LastTickMs;

    /* ─── Lock ─── */
    CRITICAL_SECTION  Lock;
};

/* ============================================================ */
/* SECTION 2: Helpers (timing, parsing, hashing)                */
/* ============================================================ */

/* QPC-based nanosecond clock */
static INIT_ONCE g_cake_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_cake_qpc_freq;

static BOOL CALLBACK cake_qpc_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (VOID)o; (VOID)p; (VOID)c;
    QueryPerformanceFrequency(&g_cake_qpc_freq);
    if (g_cake_qpc_freq.QuadPart == 0) g_cake_qpc_freq.QuadPart = 1;
    return TRUE;
}

static UINT64 cake_now_ns(VOID)
{
    LARGE_INTEGER counter;
    UINT64 ticks, freq;

    InitOnceExecuteOnce(&g_cake_qpc_once, cake_qpc_init, NULL, NULL);
    QueryPerformanceCounter(&counter);
    ticks = (UINT64)counter.QuadPart;
    freq = (UINT64)g_cake_qpc_freq.QuadPart;
    if (freq == 0) return 0;

    /* Divide before multiplying: ticks * 1e9 overflows 64-bit after
     * a short uptime on common QPC frequencies, corrupting pacing deadlines. */
    return (ticks / freq) * 1000000000ULL +
           (((ticks % freq) * 1000000000ULL) / freq);
}

static UINT64 cake_now_ms(VOID)
{
    return cake_now_ns() / 1000000ULL;
}

/* Simple Park-Miller PRNG */
static UINT32 cake_rand(UINT32 *state)
{
    UINT64 prod;
    if (!state) return 0;
    prod = (UINT64)(*state) * 16807ULL;
    *state = (UINT32)(prod % 2147483647ULL);
    if (*state == 0) *state = 1;
    return *state;
}

/* Check if power of 2 */
static BOOL cake_is_pow2(UINT32 v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

static UINT32 cake_next_pow2(UINT32 v)
{
    UINT32 r = 1;
    if (v == 0) return 1;
    while (r < v) r <<= 1;
    return r;
}

/* ============================================================ */
/* SECTION 3: IP/DSCP/TCP parsing                              */
/* ============================================================ */

/*
 * cake_extract_ipv4 — استخراج IP header info از پکت.
 *   خروجی: ihl, proto, src_ip, dst_ip, dscp, l4_off
 *   return: FALSE اگه پکت نامعتبره
 */
static BOOL cake_extract_ipv4(const UINT8 *pkt, UINT32 len,
                                 UINT32 *out_ihl, UINT8 *out_proto,
                                 UINT32 *out_src_ip, UINT32 *out_dst_ip,
                                 UINT8 *out_dscp, UINT32 *out_l4_off)
{
    UINT8 ihl, ver, tos;

    if (!pkt || len < 20) return FALSE;

    ver = (UINT8)(pkt[0] >> 4);
    if (ver != 4) return FALSE;

    ihl = (UINT8)(pkt[0] & 0x0F);
    if (ihl < 5) return FALSE;   /* حداقل 20 بایت */

    *out_ihl = (UINT32)ihl * 4u;
    if (*out_ihl > len) return FALSE;

    tos = pkt[1];
    *out_dscp = (UINT8)((tos >> 2) & 0x3F);

    *out_proto = pkt[9];

    /* src/dst in network byte order → little-endian for hashing */
    *out_src_ip = ((UINT32)pkt[12]) | ((UINT32)pkt[13] << 8) |
                  ((UINT32)pkt[14] << 16) | ((UINT32)pkt[15] << 24);
    *out_dst_ip = ((UINT32)pkt[16]) | ((UINT32)pkt[17] << 8) |
                  ((UINT32)pkt[18] << 16) | ((UINT32)pkt[19] << 24);

    *out_l4_off = *out_ihl;
    return TRUE;
}

/*
 * cake_extract_tcp — استخراج TCP info (ports, flags, payload_len)
 */
static BOOL cake_extract_tcp(const UINT8 *pkt, UINT32 len, UINT32 l4_off,
                               UINT16 *out_src_port, UINT16 *out_dst_port,
                               UINT8 *out_flags, UINT32 *out_payload_len)
{
    UINT8 tcp_hlen;
    UINT16 ip_total_len;
    UINT32 header_total;

    if (!pkt || len < l4_off + 20) return FALSE;

    *out_src_port = ((UINT16)pkt[l4_off] << 8) | pkt[l4_off + 1];
    *out_dst_port = ((UINT16)pkt[l4_off + 2] << 8) | pkt[l4_off + 3];
    *out_flags    = pkt[l4_off + 13];

    tcp_hlen = (UINT8)((pkt[l4_off + 12] >> 4) & 0x0F) * 4u;
    if (tcp_hlen < 20) return FALSE;

    header_total = l4_off + tcp_hlen;

    /* ip_total_len از IP header */
    if (len >= 4) {
        ip_total_len = ((UINT16)pkt[2] << 8) | pkt[3];
        if (ip_total_len >= header_total) {
            *out_payload_len = (UINT32)ip_total_len - header_total;
        } else {
            *out_payload_len = 0;
        }
    } else {
        *out_payload_len = 0;
    }

    return TRUE;
}

/*
 * cake_extract_udp — استخراج UDP info (ports)
 */
static BOOL cake_extract_udp(const UINT8 *pkt, UINT32 len, UINT32 l4_off,
                               UINT16 *out_src_port, UINT16 *out_dst_port)
{
    if (!pkt || len < l4_off + 8) return FALSE;

    *out_src_port = ((UINT16)pkt[l4_off] << 8) | pkt[l4_off + 1];
    *out_dst_port = ((UINT16)pkt[l4_off + 2] << 8) | pkt[l4_off + 3];
    return TRUE;
}

/*
 * cake_extract_tcp_ack_seq — استخراج ACK number (برای dedup)
 */
static UINT32 cake_extract_tcp_ack_seq(const UINT8 *pkt, UINT32 l4_off)
{
    if (!pkt) return 0;
    return ((UINT32)pkt[l4_off + 8] << 24) |
           ((UINT32)pkt[l4_off + 9] << 16) |
           ((UINT32)pkt[l4_off + 10] << 8) |
           (UINT32)pkt[l4_off + 11];
}

/* ============================================================ */
/* SECTION 4: Flow key + hashing (8-way set-associative)      */
/* ============================================================ */

/*
 * cake_flow_hash — hash یه 5-tuple با perturbation.
 *
 *   از perturbation seed استفاده می‌کنه که هر 10 ثانیه عوض می‌شه.
 *   این باعث می‌شه flowها بین slotها redistribute بشن (جلوگیری از
 *   persistent hash collision).
 *
 *   الگوریتم: FNV-1a variant با perturbation.
 */
static UINT32 cake_flow_hash(const WDNP_FLOW_KEY *key, UINT32 perturb,
                               UINT32 slot_mask)
{
    UINT32 h;

    if (!key) return 0;

    /* FNV-1a style — use SrcIP[0] for IPv4 */
    h = 2166136261u ^ perturb;
    h ^= key->SrcIP[0];   h *= 16777619u;
    h ^= key->DstIP[0];   h *= 16777619u;
    h ^= key->SrcPort; h *= 16777619u;
    h ^= key->DstPort; h *= 16777619u;
    h ^= key->Protocol;   h *= 16777619u;

    return h & slot_mask;
}

static UINT32 cake_host_hash(UINT32 ip, UINT32 perturb, UINT32 slot_mask)
{
    UINT32 h = ip ^ perturb;
    h ^= h >> 16;
    h *= 0x7feb352dU;
    h ^= h >> 15;
    h *= 0x846ca68bU;
    h ^= h >> 16;
    return h & slot_mask;
}

/*
 * cake_keys_equal — مقایسه دو flow key.
 */
static BOOL cake_keys_equal(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b)
{
    if (!a || !b) return FALSE;
    /* Use WdnpKeyEqual which handles IPv4/IPv6 correctly */
    return WdnpKeyEqual(a, b);
}

/* ============================================================ */
/* SECTION 5: DSCP → tin mapping                              */
/* ============================================================ */

UINT8 WdnpCakeDscpToTin(UINT8 dscp, UINT8 mode)
{
    UINT8 cls;

    if (mode == WDNP_CAKE_DIFFSERV_NONE ||
        mode == WDNP_CAKE_DIFFSERV_BESTEFFORT) {
        return 1;   /* default: best effort */
    }

    if (mode == WDNP_CAKE_DIFFSERV_3TIN) {
        /* 3-tin: BK / BE / EF */
        cls = (UINT8)((dscp >> 3) & 0x07);
        if (cls >= 5) return 5;   /* EF/CS5 → tin 5 (Voice) */
        if (cls == 1) return 0;   /* CS1 → tin 0 (Bulk) */
        return 1;                 /* default → tin 1 (BE) */
    }

    if (mode == WDNP_CAKE_DIFFSERV_4TIN) {
        /* 4-tin: BK / BE / Video / Voice */
        if (dscp == WDNP_DSCP_EF || (dscp >> 3) == 5) return 5;
        if ((dscp >> 3) == 4) return 4;   /* CS4 → Video */
        if ((dscp >> 3) == 1) return 0;   /* CS1 → Bulk */
        return 1;                          /* default → BE */
    }

    /* 8-tin: CS0..CS7 direct */
    cls = (UINT8)((dscp >> 3) & 0x07);
    if (dscp == WDNP_DSCP_EF) return 5;

    switch (cls) {
    case 0: return 1;   /* CS0/BE → tin 1 */
    case 1: return 0;   /* CS1/BK → tin 0 (lowest) */
    case 2: return 2;   /* CS2/LE */
    case 3: return 3;   /* CS3 */
    case 4: return 4;   /* CS4 */
    case 5: return 5;   /* CS5 / EF (highest) */
    case 6: return 6;   /* CS6 */
    case 7: return 7;   /* CS7 */
    default: return 1;
    }
}

UINT8 WdnpCakeTinToDscp(UINT8 tin)
{
    static const UINT8 map[8] = {
        WDNP_DSCP_CS1, WDNP_DSCP_CS0, WDNP_DSCP_CS2, WDNP_DSCP_CS3,
        WDNP_DSCP_CS4, WDNP_DSCP_EF,  WDNP_DSCP_CS6, WDNP_DSCP_CS7
    };
    if (tin >= 8) return WDNP_DSCP_CS0;
    return map[tin];
}

/* ============================================================ */
/* SECTION 6: NAT awareness                                   */
/* ============================================================ */

BOOL WdnpCakeIsPrivateIp(UINT32 ip)
{
    /* RFC 1918 */
    if ((ip & 0xFF000000u) == 0x0A000000u) return TRUE;   /* 10/8 */
    if ((ip & 0xFFF00000u) == 0xAC100000u) return TRUE;   /* 172.16/12 */
    if ((ip & 0xFFFF0000u) == 0xC0A80000u) return TRUE;   /* 192.168/16 */
    if ((ip & 0xFF000000u) == 0x7F000000u) return TRUE;   /* 127/8 */
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) return TRUE;   /* 169.254/16 */
    return FALSE;
}

/*
 * cake_extract_host_ip — استخراج host IP بر اساس NAT mode و isolation mode.
 *
 *   NAT_INGRESS:  از src_ip (host behind NAT)
 *   NAT_EGRESS:   از dst_ip
 *   NAT_OFF:      بر اساس isolation mode
 */
static UINT32 cake_extract_host_ip(UINT32 src_ip, UINT32 dst_ip,
                                     UINT8 nat_mode, UINT8 iso_mode)
{
    switch (iso_mode) {
    case WDNP_CAKE_ISO_NONE:
        return 0;

    case WDNP_CAKE_ISO_FLOW:
        return 0;   /* flow-based, host irrelevant */

    case WDNP_CAKE_ISO_SRCHOST:
    case WDNP_CAKE_ISO_HOSTS:
    case WDNP_CAKE_ISO_DUAL_SRC:
        return src_ip;

    case WDNP_CAKE_ISO_DSTHOST:
    case WDNP_CAKE_ISO_DUAL_DST:
        return dst_ip;

    case WDNP_CAKE_ISO_TRIPLE:
    case WDNP_CAKE_ISO_TRIPLE_PLUS:
    case WDNP_CAKE_ISO_HOST_FLOW:
        /* triple: combine both — we'll use src for host bucket */
        return src_ip;

    default:
        return src_ip;
    }

    (VOID)nat_mode;   /* handled by caller via hash */
}

/* ============================================================ */
/* SECTION 7: Overhead + MPU compensation                     */
/* ============================================================ */

/*
 * cake_adjusted_len — محاسبه طول مؤثر پکت با overhead و MPU.
 *
 *   adjusted = max(pkt_len + overhead, mpu)
 *
 *   overhead می‌تونه منفی باشه (مثلاً Ethernet = -6 چون CRC حذف شده)
 *   mpu حداقل اندازه‌ست (معمولاً 64)
 *
 *   PTM/ATM: اگه فعال باشن، overhead اضافی اضافه می‌شه:
 *     PTM: 64/65 → overhead × 65/64
 *     ATM: 53-byte cells, 48 payload → ceil(len / 48) × 53
 */
static UINT32 cake_adjusted_len(UINT32 pkt_len, const WDNP_CAKE_CONFIG *cfg)
{
    INT64 adjusted;
    INT64 overhead;

    if (!cfg) return pkt_len;

    overhead = (INT64)cfg->OverheadBytes;
    adjusted = (INT64)pkt_len + overhead;

    /* PTM (64b/65b encoding) */
    if (cfg->PtmMode == WDNP_CAKE_PTM_PTM) {
        adjusted = (adjusted * 65) / 64;
    }
    /* ATM (53-byte cells, 48 payload) */
    else if (cfg->PtmMode == WDNP_CAKE_PTM_ATM) {
        UINT64 cells = ((UINT64)adjusted + 47) / 48;
        adjusted = (INT64)(cells * 53);
    }

    /* MPU */
    if (cfg->EnableMpu) {
        UINT16 mpu = cfg->MpuBytes ? cfg->MpuBytes : 64;
        if (adjusted < (INT64)mpu) adjusted = (INT64)mpu;
    }

    if (adjusted < 1) adjusted = 1;
    if (adjusted > 0xFFFFFFFFLL) adjusted = 0xFFFFFFFFLL;

    return (UINT32)adjusted;
}

/* ============================================================ */
/* SECTION 8: Pure ACK detection                               */
/* ============================================================ */

/*
 * cake_is_pure_ack — آیا این پکت یه pure TCP ACK هست؟
 *
 *   pure ACK: TCP، ACK flag set، بدون SYN/FIN/RST/PSH، payload = 0
 *
 *   این ACKها برای ACK filter مهم هستن.
 */
static BOOL cake_is_pure_ack(const UINT8 *pkt, UINT32 len, UINT8 proto,
                               UINT32 l4_off)
{
    UINT8 flags;
    UINT8 tcp_hlen;
    UINT16 ip_total_len;
    UINT32 header_total;

    if (proto != 6) return FALSE;   /* فقط TCP */
    if (len < l4_off + 14) return FALSE;

    flags = pkt[l4_off + 13];

    /* ACK باید set باشه */
    if (!(flags & 0x10)) return FALSE;

    /* SYN/FIN/RST/PSH نباید set باشن */
    if (flags & 0x02) return FALSE;   /* SYN */
    if (flags & 0x01) return FALSE;   /* FIN */
    if (flags & 0x04) return FALSE;   /* RST */
    if (flags & 0x08) return FALSE;   /* PSH */

    /* payload باید 0 باشه */
    tcp_hlen = (UINT8)((pkt[l4_off + 12] >> 4) & 0x0F) * 4u;
    if (tcp_hlen < 20) return FALSE;

    header_total = l4_off + tcp_hlen;

    if (len >= 4) {
        ip_total_len = ((UINT16)pkt[2] << 8) | pkt[3];
        if (ip_total_len > header_total) return FALSE;   /* داره payload */
    }

    return TRUE;
}

/* ============================================================ */
/* SECTION 9: ECN detection                                    */
/* ============================================================ */

/*
 * cake_is_ecn_capable — آیا پکت ECN-capable هست؟
 *
 *   ECT(0) = 0x02, ECT(1) = 0x01, CE = 0x03
 *   اگه TOS bits 1 یا 2 ست باشن، ECN-capable هست.
 */
static BOOL cake_is_ecn_capable(const UINT8 *pkt, UINT32 len)
{
    UINT8 tos;
    if (!pkt || len < 2) return FALSE;
    tos = pkt[1];
    return (tos & 0x03) != 0;   /* ECT(0), ECT(1), یا CE */
}

/* ============================================================ */
/* SECTION 10: Host / Flow lookup (8-way set-associative)     */
/* ============================================================ */

/*
 * cake_host_get_or_create — پیدا یا ایجاد host bucket.
 *
 *   8-way set-associative: 8 slot احتمالی برای هر host.
 *   اگه host پیدا شد → برگردون
 *   اگه slot خالی بود → host جدید بساز
 *   وگرنه → LRU eviction (قدیمی‌ترین host رو evict کن)
 */
static WDNP_CAKE_HOST *cake_host_get_or_create(WDNP_CAKE *c,
                                                 UINT32 ip,
                                                 UINT64 now_ms)
{
    UINT32 start, i;
    WDNP_CAKE_HOST *free_slot = NULL;
    WDNP_CAKE_HOST *lru = NULL;
    UINT32 lru_idx = 0;

    start = cake_host_hash(ip, c->Perturb, c->HostSlotMask);

    for (i = 0; i < WDNP_CAKE_WAYS; i++) {
        UINT32 k = (start + i) & c->HostSlotMask;
        WDNP_CAKE_HOST *h = &c->Hosts[k];

        if (h->InUse && h->Ip == ip) {
            h->LastSeenMs = now_ms;
            return h;
        }

        if (!h->InUse && !free_slot) {
            free_slot = h;
        }

        if (h->InUse && (!lru || h->LastSeenMs < lru->LastSeenMs)) {
            lru = h;
            lru_idx = k;
        }
    }

    /* اگه slot خالی نبود، LRU evict کن */
    if (!free_slot) {
        if (!lru) return NULL;
        ZeroMemory(lru, sizeof(*lru));
        free_slot = lru;
        (VOID)lru_idx;
    }

    /* host جدید */
    ZeroMemory(free_slot, sizeof(*free_slot));
    free_slot->Ip = ip;
    free_slot->Hash = cake_host_hash(ip, c->Perturb, c->HostSlotMask);
    free_slot->InUse = TRUE;
    free_slot->FirstSeenMs = now_ms;
    free_slot->LastSeenMs = now_ms;

    WdnpDrrHostInit(&free_slot->Drr, c->Cfg.HostQuantum);

    {
        UINT32 t;
        for (t = 0; t < WDNP_CAKE_TINS; t++) {
            free_slot->TinHead[t] = 0xFFFFFFFFu;
            free_slot->TinTail[t] = 0xFFFFFFFFu;
        }
    }

    c->ActiveHostCount++;
    return free_slot;
}

/*
 * cake_flow_get_or_create — پیدا یا ایجاد flow slot.
 *
 *   8-way set-associative با perturbation.
 *   اگه پیدا شد → برگردون
 *   اگه slot خالی بود → flow جدید بساز
 *   وگرنه → LRU eviction (با COBALT reset)
 */
static WDNP_CAKE_FLOW *cake_flow_get_or_create(WDNP_CAKE *c,
                                                  const WDNP_FLOW_KEY *key,
                                                  UINT32 host_idx,
                                                  UINT8 tin,
                                                  UINT64 now_ms)
{
    UINT32 start, i;
    UINT32 hash;
    WDNP_CAKE_FLOW *free_slot = NULL;
    WDNP_CAKE_FLOW *lru = NULL;
    UINT32 lru_idx = 0;

    hash = cake_flow_hash(key, c->Perturb, c->FlowSlotMask);
    start = hash & c->FlowSlotMask;

    for (i = 0; i < WDNP_CAKE_WAYS; i++) {
        UINT32 k = (start + i) & c->FlowSlotMask;
        WDNP_CAKE_FLOW *f = &c->Flows[k];

        if (f->InUse && f->Hash == hash) {
            f->LastEnqueueMs = now_ms;
            return f;
        }

        if (!f->InUse && !free_slot) {
            free_slot = f;
        }

        if (f->InUse && (!lru || f->LastEnqueueMs < lru->LastEnqueueMs)) {
            lru = f;
            lru_idx = k;
        }
    }

    /* LRU eviction */
    if (!free_slot) {
        if (!lru) return NULL;
        /* drain packet nodes از flow evict شده */
        {
            WDNP_CAKE_PKT_NODE *n = lru->Head;
            while (n) {
                WDNP_CAKE_PKT_NODE *next = n->Next;
                if (n->PktData) HeapFree(GetProcessHeap(), 0, n->PktData);
                HeapFree(GetProcessHeap(), 0, n);
                n = next;
            }
        }
        ZeroMemory(lru, sizeof(*lru));
        free_slot = lru;
        (VOID)lru_idx;
    }

    /* flow جدید */
    ZeroMemory(free_slot, sizeof(*free_slot));
    free_slot->Hash = hash;
    free_slot->HostIdx = host_idx;
    free_slot->Tin = tin;
    free_slot->InUse = TRUE;
    free_slot->NextActive = 0xFFFFFFFFu;
    free_slot->PrevActive = 0xFFFFFFFFu;
    free_slot->FirstSeenMs = now_ms;
    free_slot->LastEnqueueMs = now_ms;

    /* COBALT init (per-flow) */
    WdnpCobaltInit(&free_slot->Cobalt, c->Cfg.CobaltTargetMs,
                    c->Cfg.CobaltIntervalMs);

    /* DRR++ init */
    WdnpDrrFlowInit(&free_slot->Drr, c->Cfg.FlowQuantum);

    c->ActiveFlowCount++;
    return free_slot;
}

/* ============================================================ */
/* SECTION 11: Lifecycle (Init/Destroy/Reset)                 */
/* ============================================================ */

static void cake_init_tins(WDNP_CAKE *c)
{
    UINT32 i;
    static const UINT8 prio[8] = { 7, 3, 4, 5, 2, 0, 6, 6 };
    static const UINT32 weight[8] = { 1, 8, 4, 4, 4, 16, 4, 4 };
    static const UINT32 threshold[8] = { 100, 93, 75, 50, 50, 25, 50, 50 };

    for (i = 0; i < WDNP_CAKE_TINS; i++) {
        WDNP_CAKE_TIN *t = &c->Tins[i];
        ZeroMemory(t, sizeof(*t));
        t->TinIndex = (UINT8)i;
        t->Priority = prio[i];
        t->Weight = weight[i];
        t->EffectiveWeight = weight[i];
        t->Quantum = c->Cfg.HostQuantum;
        t->FlowQuantum = c->Cfg.FlowQuantum;
        t->BandwidthThresholdPct = threshold[i];
        t->Demoted = FALSE;
        t->BytesThisInterval = 0;
        t->LastIntervalMs = 0;
        t->Deficit = 0;
        WdnpDrrTinInit(&t->Drr, weight[i], threshold[i]);
    }
}

BOOL WdnpCakeInit(WDNP_CAKE **out, const WDNP_CAKE_CONFIG *cfg)
{
    WDNP_CAKE *c;
    UINT32 flows, hosts;

    if (!out) return FALSE;
    *out = NULL;

    c = (WDNP_CAKE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    if (!c) return FALSE;

    if (cfg) {
        c->Cfg = *cfg;
    } else {
        ZeroMemory(&c->Cfg, sizeof(c->Cfg));
        c->Cfg.Enabled = FALSE;
    }

    flows = c->Cfg.MaxFlows ? c->Cfg.MaxFlows : WDNP_CAKE_DEFAULT_FLOWS;
    hosts = c->Cfg.MaxHosts ? c->Cfg.MaxHosts : WDNP_CAKE_DEFAULT_HOSTS;

    if (!cake_is_pow2(flows)) flows = cake_next_pow2(flows);
    if (!cake_is_pow2(hosts)) hosts = cake_next_pow2(hosts);

    if (flows < WDNP_CAKE_MIN_FLOWS) flows = WDNP_CAKE_MIN_FLOWS;
    if (flows > WDNP_CAKE_MAX_FLOWS) flows = WDNP_CAKE_MAX_FLOWS;
    if (hosts < 64) hosts = 64;
    if (hosts > WDNP_CAKE_MAX_HOSTS) hosts = WDNP_CAKE_MAX_HOSTS;

    c->FlowSlots = flows;
    c->FlowSlotMask = flows - 1;
    c->HostSlots = hosts;
    c->HostSlotMask = hosts - 1;

    c->Flows = (WDNP_CAKE_FLOW *)HeapAlloc(GetProcessHeap(),
                                              HEAP_ZERO_MEMORY,
                                              flows * sizeof(WDNP_CAKE_FLOW));
    c->Hosts = (WDNP_CAKE_HOST *)HeapAlloc(GetProcessHeap(),
                                             HEAP_ZERO_MEMORY,
                                             hosts * sizeof(WDNP_CAKE_HOST));

    if (!c->Flows || !c->Hosts) {
        if (c->Flows) HeapFree(GetProcessHeap(), 0, c->Flows);
        if (c->Hosts) HeapFree(GetProcessHeap(), 0, c->Hosts);
        HeapFree(GetProcessHeap(), 0, c);
        return FALSE;
    }

    /* Init next/prev pointers */
    {
        UINT32 i;
        for (i = 0; i < flows; i++) {
            c->Flows[i].NextActive = 0xFFFFFFFFu;
            c->Flows[i].PrevActive = 0xFFFFFFFFu;
        }
        for (i = 0; i < hosts; i++) {
            UINT32 t;
            for (t = 0; t < WDNP_CAKE_TINS; t++) {
                c->Hosts[i].TinHead[t] = 0xFFFFFFFFu;
                c->Hosts[i].TinTail[t] = 0xFFFFFFFFu;
            }
        }
    }

    cake_init_tins(c);

    c->PerturbSeed = 0xC0FFEEu;
    c->Perturb = 0xC0FFEEu;
    c->LastPerturbMs = cake_now_ms();

    c->MemLimitBytes = (UINT64)c->Cfg.MemLimitKb * 1024ULL;
    if (c->MemLimitBytes == 0) c->MemLimitBytes = WDNP_CAKE_DEFAULT_MEMLIMIT_KB * 1024ULL;

    WdnpShaperModeInit(&c->Shaper, c->Cfg.BandwidthBps);

    c->Autorate.Enabled = c->Cfg.AutorateIngress;
    c->Autorate.WindowStartMs = cake_now_ms();
    c->Autorate.BytesInWindow = 0;
    c->Autorate.LastEstimateBps = 0;
    c->Autorate.LastUpdateMs = cake_now_ms();
    c->Autorate.HeadroomPct = WDNP_CAKE_AUTORATE_HEADROOM_PCT;

    c->AckBudgetRemaining = c->Cfg.AckBudgetPerSec ?
                              c->Cfg.AckBudgetPerSec : WDNP_CAKE_ACK_BUDGET_DEFAULT;
    c->AckWindowStartMs = cake_now_ms();

    InitializeCriticalSection(&c->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "CAKE init: flows=%u hosts=%u bw=%llu bps rtt=%ums "
        "diffserv=%u nat=%u ack_filter=%u memlimit=%lluKB\n",
        flows, hosts,
        (unsigned long long)c->Cfg.BandwidthBps,
        c->Cfg.RttMs,
        c->Cfg.DiffservMode, c->Cfg.NatMode,
        c->Cfg.AckFilterMode,
        (unsigned long long)(c->MemLimitBytes / 1024));

    *out = c;
    return TRUE;
}

VOID WdnpCakeDestroy(WDNP_CAKE *c)
{
    if (!c) return;

    EnterCriticalSection(&c->Lock);

    /* Free all packet nodes */
    if (c->Flows) {
        UINT32 i;
        for (i = 0; i < c->FlowSlots; i++) {
            WDNP_CAKE_PKT_NODE *n = c->Flows[i].Head;
            while (n) {
                WDNP_CAKE_PKT_NODE *next = n->Next;
                if (n->PktData) HeapFree(GetProcessHeap(), 0, n->PktData);
                HeapFree(GetProcessHeap(), 0, n);
                n = next;
            }
        }
        HeapFree(GetProcessHeap(), 0, c->Flows);
    }

    if (c->Hosts) {
        HeapFree(GetProcessHeap(), 0, c->Hosts);
    }

    LeaveCriticalSection(&c->Lock);
    DeleteCriticalSection(&c->Lock);

    HeapFree(GetProcessHeap(), 0, c);
}

VOID WdnpCakeReset(WDNP_CAKE *c)
{
    UINT32 i, t;

    if (!c) return;

    EnterCriticalSection(&c->Lock);

    /* Free all packet nodes */
    for (i = 0; i < c->FlowSlots; i++) {
        WDNP_CAKE_FLOW *f = &c->Flows[i];
        WDNP_CAKE_PKT_NODE *n = f->Head;
        while (n) {
            WDNP_CAKE_PKT_NODE *next = n->Next;
            if (n->PktData) HeapFree(GetProcessHeap(), 0, n->PktData);
            HeapFree(GetProcessHeap(), 0, n);
            n = next;
        }
        ZeroMemory(f, sizeof(*f));
        f->NextActive = 0xFFFFFFFFu;
        f->PrevActive = 0xFFFFFFFFu;
    }

    for (i = 0; i < c->HostSlots; i++) {
        ZeroMemory(&c->Hosts[i], sizeof(c->Hosts[i]));
        for (t = 0; t < WDNP_CAKE_TINS; t++) {
            c->Hosts[i].TinHead[t] = 0xFFFFFFFFu;
            c->Hosts[i].TinTail[t] = 0xFFFFFFFFu;
        }
    }

    cake_init_tins(c);

    c->TotalEnqueued = 0;
    c->TotalDequeued = 0;
    c->TotalDropped = 0;
    c->TotalMarked = 0;
    c->TotalPaced = 0;
    c->TotalAcksSeen = 0;
    c->TotalAcksFiltered = 0;
    c->TotalDscpWash = 0;
    c->ActiveFlowCount = 0;
    c->ActiveHostCount = 0;
    c->SparseFlowCount = 0;
    c->BulkFlowCount = 0;
    c->MemUsageBytes = 0;

    LeaveCriticalSection(&c->Lock);
}

/* ============================================================ */
/* SECTION 12: ACK filter                                       */
/* ============================================================ */

/*
 * cake_ack_filter_check — بررسی ACK filter برای یه پکت.
 *
 *   اگر پکت pure ACK باشه:
 *     1. ACK budget چک می‌شه (per-second global)
 *     2. Per-flow dedup: اگه ACK seq با آخرین ACK یکی باشه و در پنجره 1ms
 *     3. Aggressive mode: پکت‌های کوچک (<60B) هم drop می‌شن
 *
 *   خروجی:
 *     TRUE  = ACK هست و باید فیلتر (drop) بشه
 *     FALSE = عبور کنه
 */
static BOOL cake_ack_filter_check(WDNP_CAKE *c,
                                    WDNP_CAKE_FLOW *f,
                                    UINT8 is_ack,
                                    UINT32 ack_seq,
                                    UINT32 pkt_len,
                                    UINT64 now_ms)
{
    UINT32 budget;
    UINT8 mode;

    if (!c || !f) return FALSE;

    mode = c->Cfg.AckFilterMode;
    if (mode == WDNP_CAKE_ACKFILTER_OFF) return FALSE;
    if (!is_ack) return FALSE;

    c->TotalAcksSeen++;

    /* Aggressive mode: drop small ACKs */
    if (mode == WDNP_CAKE_ACKFILTER_ACKS_AGGR && pkt_len < 60) {
        c->TotalAcksFiltered++;
        return TRUE;
    }

    /* Budget window reset */
    if (now_ms - c->AckWindowStartMs >= 1000) {
        c->AckWindowStartMs = now_ms;
        c->AckBudgetRemaining = c->Cfg.AckBudgetPerSec ?
                                  c->Cfg.AckBudgetPerSec :
                                  WDNP_CAKE_ACK_BUDGET_DEFAULT;
    }

    budget = c->AckBudgetRemaining;
    if (budget == 0) return FALSE;   /* budget exhausted */

    /* Per-flow dedup */
    if (f->LastAckSeq == ack_seq &&
        (now_ms - f->LastAckMs) < 1) {
        /* duplicate ACK در 1ms window → drop */
        c->TotalAcksFiltered++;
        c->AckBudgetRemaining--;
        return TRUE;
    }

    /* First ACK or different seq — allow but track */
    f->LastAckMs = now_ms;
    f->LastAckSeq = ack_seq;
    f->AckCountInWindow++;

    return FALSE;
}

/* ============================================================ */
/* SECTION 13: Enqueue (main entry point)                     */
/* ============================================================ */

INT WdnpCakeProcessEx(WDNP_CAKE *c,
                        const WDNP_FLOW_KEY *key,
                        UINT8 *pkt, UINT32 pkt_len,
                        UINT64 context_id, UINT64 now_ms)
{
    UINT32 ihl, l4_off, src_ip, dst_ip, host_ip;
    UINT8 proto, dscp, tcp_flags = 0;
    UINT16 src_port = 0, dst_port = 0;
    UINT32 payload_len = 0;
    UINT32 ack_seq = 0;
    BOOL is_ack, ecn_capable;
    UINT8 tin;
    WDNP_CAKE_HOST *host;
    WDNP_CAKE_FLOW *flow;
    WDNP_CAKE_PKT_NODE *node;
    UINT32 adjusted_len;
    UINT32 host_idx;
    BOOL should_drop;

    if (!c || !key || !pkt || pkt_len == 0) {
        return WDNP_CAKE_RC_PASS;
    }

    if (!c->Cfg.Enabled) {
        return WDNP_CAKE_RC_PASS;
    }

    /* Parse IPv4 */
    if (!cake_extract_ipv4(pkt, pkt_len, &ihl, &proto, &src_ip, &dst_ip,
                            &dscp, &l4_off)) {
        return WDNP_CAKE_RC_PASS;   /* fail-open */
    }

    /* Parse L4 */
    if (proto == 6) {
        if (!cake_extract_tcp(pkt, pkt_len, l4_off,
                                &src_port, &dst_port, &tcp_flags, &payload_len)) {
            return WDNP_CAKE_RC_PASS;
        }
        ack_seq = cake_extract_tcp_ack_seq(pkt, l4_off);
    } else if (proto == 17) {
        if (!cake_extract_udp(pkt, pkt_len, l4_off, &src_port, &dst_port)) {
            return WDNP_CAKE_RC_PASS;
        }
    }

    is_ack = cake_is_pure_ack(pkt, pkt_len, proto, l4_off);
    ecn_capable = cake_is_ecn_capable(pkt, pkt_len);

    /* Determine tin */
    tin = WdnpCakeDscpToTin(dscp, c->Cfg.DiffservMode);
    if (tin >= WDNP_CAKE_TINS) tin = 1;

    /* Compute adjusted length */
    adjusted_len = cake_adjusted_len(pkt_len, &c->Cfg);

    EnterCriticalSection(&c->Lock);

    /* Memory limit check */
    if (c->MemUsageBytes + sizeof(WDNP_CAKE_PKT_NODE) > c->MemLimitBytes) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_FULL;
    }

    /* Host lookup */
    host_ip = cake_extract_host_ip(src_ip, dst_ip, c->Cfg.NatMode,
                                     c->Cfg.IsolationMode);
    host = cake_host_get_or_create(c, host_ip, now_ms);
    if (!host) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_FULL;
    }
    host_idx = (UINT32)(host - c->Hosts);

    /* Flow lookup */
    flow = cake_flow_get_or_create(c, key, host_idx, tin, now_ms);
    if (!flow) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_FULL;
    }

    /* ACK filter */
    if (cake_ack_filter_check(c, flow, is_ack, ack_seq, pkt_len, now_ms)) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalAcksFiltered);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_ACK;
    }

    /* Flow limit */
    if (c->Cfg.FlowLimit > 0 && flow->LenPkts >= c->Cfg.FlowLimit) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_DROP;
    }

    /* Bufferbloat-driven early drop (only for non-EF traffic).
     *
     * ★ FIX: Only drop when the flow's queue is actually building.
     *   Previously this dropped every non-EF packet whenever the
     *   global bufferbloat severity exceeded 70, regardless of
     *   whether the queue had any packets. Because TcpInfer saw
     *   those drops as "loss" and fed them back to Bufferbloat
     *   as "high severity", this created a feedback loop:
     *
     *     drop → loss signal → higher severity → more drops → ...
     *
     *   We now require the flow queue to be at least half-full
     *   before dropping, and cap drop_prob at 5%.
     */
    if (c->BufferbloatSeverity > 70 &&
        flow->LenPkts > 16 &&          /* queue actually building */
        tin != 5 /* EF */) {
        UINT32 drop_prob = ((UINT32)c->BufferbloatSeverity - 70) * 65535 / 30;
        UINT32 r;
        if (drop_prob > 3277) drop_prob = 3277;   /* cap at 5% */
        r = cake_rand(&c->PerturbSeed) % 65536;
        if (r < drop_prob) {
            WdxControlCakeDrop("bufferbloat", flow->LenPkts);
            InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
            LeaveCriticalSection(&c->Lock);
            return WDNP_CAKE_RC_DROP;
        }
    }

    /* Allocate node */
    node = (WDNP_CAKE_PKT_NODE *)HeapAlloc(GetProcessHeap(),
                                              HEAP_ZERO_MEMORY,
                                              sizeof(WDNP_CAKE_PKT_NODE));
    if (!node) {
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_FULL;
    }

    /* ★★ CAKE مالک کپی پکت است — جلوگیری از use-after-free */
    node->PktData = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, pkt_len);
    if (!node->PktData) {
        HeapFree(GetProcessHeap(), 0, node);
        InterlockedIncrement64((volatile LONG64 *)&c->TotalDropped);
        LeaveCriticalSection(&c->Lock);
        return WDNP_CAKE_RC_FULL;
    }
    WdnpCopy(node->PktData, pkt, pkt_len);
    node->PktLen      = pkt_len;
    node->EnqueueMs   = now_ms;
    /* ★ FIX: Store caller-compatible hash, NOT internal slot hash.
     *   The relay layer computes WdnpKeyHash(key) to match this,
     *   so dequeue tracking works. flow->Hash is the internal
     *   perturbed slot index and is NOT stable across calls. */
    node->FlowHash    = WdnpKeyHash(key);
    node->ContextId   = context_id;
    node->Dscp        = dscp;
    node->Tin         = tin;
    node->IsAck       = is_ack ? 1 : 0;
    node->IsEcn       = ecn_capable ? 1 : 0;
    node->AdjustedLen = adjusted_len;
    node->Next        = NULL;

    /* Append to flow queue */
    if (flow->Tail) {
        flow->Tail->Next = node;
    } else {
        flow->Head = node;
    }
    flow->Tail = node;
    flow->LenPkts++;
    flow->LenBytes += adjusted_len;
    if (flow->LenPkts > flow->PeakLen) flow->PeakLen = flow->LenPkts;
    flow->Enqueued++;
    flow->LastEnqueueMs = now_ms;

    /* DRR++ PacketsQueued update */
    flow->Drr.PacketsQueued = flow->LenPkts;

    /* Host stats */
    host->FlowCount++;
    host->Bytes += adjusted_len;
    host->Packets++;
    if (host->FlowCount > host->FlowCountPeak) {
        host->FlowCountPeak = host->FlowCount;
    }

    /* Tin stats */
    {
        WDNP_CAKE_TIN *t = &c->Tins[tin];
        t->PacketsSent++;
        t->BytesSent += adjusted_len;
        t->FlowCount++;
        if (flow->LenPkts == 1) {
            t->ActiveFlows++;
            /* ★ FIX: increment host->TinActive on first packet of flow.
             *   Without this, WdnpCakeDequeue's `if (h->TinActive[tin]==0) continue`
             *   skips every host, returns "empty", and packets stay stuck
             *   in CAKE's queue forever. Internet dies. */
            host->TinActive[tin]++;
        }
    }

    /* COBALT on enqueue — check sojourn for early drop signal */
    /* (Actual COBALT drop decision happens on dequeue, but BLUE updates here) */
    if (flow->LenPkts > 1) {
        WdnpCobaltBlueUpdate(&flow->Cobalt, now_ms, TRUE);
    }

    c->TotalEnqueued++;
    c->MemUsageBytes += sizeof(WDNP_CAKE_PKT_NODE);

    /* Sparse/bulk classification */
    if (flow->LenPkts <= WDNP_CAKE_SPARSE_THRESHOLD) {
        if (flow->Drr.SparseBoostActive == FALSE) {
            c->SparseFlowCount++;
        }
    } else if (flow->LenPkts > WDNP_CAKE_BULK_THRESHOLD) {
        c->BulkFlowCount++;
    }

    /* ★ Auto-cal: track per-direction bytes */
    if (c->Cfg.AutoCalibrate) {
        BOOL _out = WdnpCakeIsPrivateIp(key->SrcIP[0]);
        if (_out) c->AutoCal.WindowBytesOut += pkt_len;
        else      c->AutoCal.WindowBytesIn  += pkt_len;
    }

    LeaveCriticalSection(&c->Lock);
    return WDNP_CAKE_RC_OK;
}

/* Observe game traffic for link-rate accounting only. This function deliberately
 * does not parse, enqueue, classify, mark, pace, or retain the packet. */
VOID WdnpCakeAccountBytes(WDNP_CAKE *c, UINT8 direction,
                           UINT32 pkt_len, UINT64 now_ms)
{
    UINT32 adjusted_len;
    UINT64 ignored_deadline_ns = 0;
    if (!c || !c->Cfg.Enabled || pkt_len == 0 || direction > 1u) return;
    adjusted_len = cake_adjusted_len(pkt_len, &c->Cfg);
    EnterCriticalSection(&c->Lock);
    if (direction == 0u) {
        c->GameBytesTx += pkt_len;
        if (c->Cfg.AutoCalibrate) c->AutoCal.WindowBytesOut += pkt_len;
    } else {
        c->GameBytesRx += pkt_len;
        if (c->Cfg.AutoCalibrate) c->AutoCal.WindowBytesIn += pkt_len;
        if (c->Autorate.Enabled) c->Autorate.BytesInWindow += adjusted_len;
    }
    /* Reserve this bypassed packet's wire time in the link budget without
     * assigning it a deadline or taking ownership. The game packet itself is
     * still forwarded immediately; subsequent CAKE packets account for its
     * bytes when computing their absolute pacing deadlines. */
    WdnpShaperModeComputePaceEx(&c->Shaper, adjusted_len,
                                cake_now_ns(), &ignored_deadline_ns);
    (VOID)now_ms;
    LeaveCriticalSection(&c->Lock);
}

/* Compatibility wrapper: callers without a per-packet cookie keep old behavior. */
INT WdnpCakeProcess(WDNP_CAKE *c, const WDNP_FLOW_KEY *key,
                    UINT8 *pkt, UINT32 pkt_len, UINT64 now_ms)
{
    return WdnpCakeProcessEx(c, key, pkt, pkt_len, 0, now_ms);
}

/* ============================================================ */
/* SECTION 14: Dequeue (DRR++ + tin priority + shaper)       */
/* ============================================================ */

/*
 * cake_select_tin — انتخاب tin با priority.
 *
 *   tin با priority عدد کمتر اول serve می‌شه.
 *   اگه tin demote شده باشه، priority بالاتر می‌گیره (عدد بزرگ‌تر).
 */
static INT32 cake_select_tin(WDNP_CAKE *c)
{
    INT32 best = -1;
    UINT8 best_prio = 0xFF;
    UINT32 i;

    for (i = 0; i < WDNP_CAKE_TINS; i++) {
        WDNP_CAKE_TIN *t = &c->Tins[i];
        UINT8 p;

        if (t->ActiveFlows == 0 && t->FlowCount == 0) continue;

        p = t->Priority;
        if (t->Demoted) p += 4;   /* demote: lower priority */

        if (p < best_prio) {
            best_prio = p;
            best = (INT32)i;
        }
    }
    return best;
}

/*
 * cake_find_serve_flow — پیدا کردن flow قابل serve در یه host-tin.
 *
 *   1. iterate flows در host-tin
 *   2. add quantum (DRR++)
 *   3. اگه deficit >= pkt_len → serve
 *   4. اگه نه → skip
 */
static WDNP_CAKE_FLOW *cake_find_serve_flow(WDNP_CAKE *c,
                                               WDNP_CAKE_HOST *h,
                                               UINT8 tin,
                                               UINT64 now_ms)
{
    UINT32 fi;
    WDNP_CAKE_FLOW *best = NULL;
    UINT32 best_pkts = 0xFFFFFFFFu;

    for (fi = 0; fi < c->FlowSlots; fi++) {
        WDNP_CAKE_FLOW *f = &c->Flows[fi];

        if (!f->InUse) continue;
        if (f->HostIdx != (UINT32)(h - c->Hosts)) continue;
        if (f->Tin != tin) continue;
        if (f->LenPkts == 0) continue;

        /* Add quantum for this round */
        WdnpDrrFlowAddQuantum(&f->Drr);

        /* Check if can serve head packet */
        if (f->Head) {
            if (WdnpDrrFlowCanServe(&f->Drr, f->Head->AdjustedLen)) {
                /* Prefer sparse flows */
                if (WdnpDrrFlowIsSparse(&f->Drr)) {
                    return f;   /* sparse flows first */
                }
                if (f->LenPkts < best_pkts) {
                    best = f;
                    best_pkts = f->LenPkts;
                }
            }
        }
    }

    (VOID)now_ms;
    return best;
}

INT WdnpCakeDequeueEx(WDNP_CAKE *c,
                       UINT8 **out_pkt, UINT32 *out_len,
                       UINT32 *out_flow_hash,
                       UINT32 *out_pace_us,
                       UINT64 *out_context_id,
                       UINT64 *out_pace_at_ns,
                       UINT64 now_ms)
{
    INT32 tin_idx;
    UINT8 tin;
    UINT32 hi;
    WDNP_CAKE_HOST *host = NULL;
    WDNP_CAKE_FLOW *flow = NULL;
    WDNP_CAKE_PKT_NODE *node;
    UINT64 now_ns;
    UINT64 pace_at_ns = 0;
    UINT32 pace_us;
    UINT32 sojourn_ms;
    BOOL should_drop;

    if (!c || !out_pkt) return 1;

    if (!c->Cfg.Enabled) return 1;

    if (out_len) *out_len = 0;
    if (out_flow_hash) *out_flow_hash = 0;
    if (out_pace_us) *out_pace_us = 0;
    if (out_context_id) *out_context_id = 0;
    if (out_pace_at_ns) *out_pace_at_ns = 0;

    EnterCriticalSection(&c->Lock);

    /* Select tin */
    tin_idx = cake_select_tin(c);
    if (tin_idx < 0) {
        /* Queue empty — drain shaper */
        now_ns = cake_now_ns();
        WdnpShaperModeDrain(&c->Shaper, now_ns);
        LeaveCriticalSection(&c->Lock);
        return 1;
    }
    tin = (UINT8)tin_idx;

    /* Find host with active flows on this tin */
    for (hi = 0; hi < c->HostSlots; hi++) {
        WDNP_CAKE_HOST *h = &c->Hosts[hi];
        if (!h->InUse) continue;
        if (h->TinActive[tin] == 0) continue;

        /* Add host quantum */
        WdnpDrrHostAddQuantum(&h->Drr);

        /* Find serveable flow */
        flow = cake_find_serve_flow(c, h, tin, now_ms);
        if (flow) {
            host = h;
            break;
        }
    }

    if (!flow || !flow->Head) {
        LeaveCriticalSection(&c->Lock);
        return 1;
    }

    node = flow->Head;

    /* COBALT check — should we drop? */
    sojourn_ms = (UINT32)(now_ms - node->EnqueueMs);
    /* ─────────────────────────────────────────────────────────────
     * Issue 15 — pass an out_ecn_mark slot. When COBALT decides the
     * packet should be ECN-marked (instead of dropped), the function
     * returns FALSE with *ecn_mark=TRUE. We then set the CE bit on
     * the packet and recompute the IP checksum. The original code
     * returned FALSE and let the packet through verbatim, which
     * meant ECN marking never actually happened on the wire.
     * ───────────────────────────────────────────────────────────── */
    {
        BOOL ecn_mark = FALSE;
        BOOL queue_full = (c->Cfg.FlowLimit > 0 &&
                           flow->LenPkts >= c->Cfg.FlowLimit);
        should_drop = WdnpCobaltShouldDrop(&flow->Cobalt, now_ms, sojourn_ms,
                                             queue_full,
                                             node->IsEcn ? TRUE : FALSE,
                                             &ecn_mark);

        if (!should_drop && ecn_mark) {
            /* Set CE bit (TOS lower 2 bits = 0x03) on the outgoing
             * packet and recompute the IP header checksum. */
            UINT8 *pkt_bytes = node->PktData;
            UINT32 pkt_len_local = node->PktLen;

            if (pkt_bytes && pkt_len_local >= 20 &&
                (pkt_bytes[0] >> 4) == 4) {
                /* TOS is byte 1. The 16-bit word at offset 0 is
                 * (ihl_byte << 8) | tos_byte. The IP checksum is over
                 * 16-bit words, so we use the standard delta formula:
                 *   new_checksum = ~(~old_checksum + ~old_word + new_word)
                 * where old_word is the original (ihl<<8 | tos) and
                 * new_word is the same ihl with the new TOS. */
                UINT8 old_tos = pkt_bytes[1];
                UINT8 new_tos = (UINT8)((old_tos & 0xFC) | 0x03);  /* CE = 0x03 */

                if (old_tos != new_tos) {
                    UINT16 old_cs    = (UINT16)(((UINT16)pkt_bytes[10] << 8) | pkt_bytes[11]);
                    UINT16 old_word = (UINT16)(((UINT16)pkt_bytes[0] << 8) | old_tos);
                    UINT16 new_word = (UINT16)(((UINT16)pkt_bytes[0] << 8) | new_tos);
                    UINT32 sum;
                    UINT16 new_cs;

                    sum = (UINT32)(~old_cs & 0xFFFFu)
                        + (UINT32)(~old_word & 0xFFFFu)
                        + (UINT32)new_word;
                    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
                    new_cs = (UINT16)(~sum);

                    pkt_bytes[1]  = new_tos;
                    pkt_bytes[10] = (UINT8)(new_cs >> 8);
                    pkt_bytes[11] = (UINT8)new_cs;
                }
            }
        }
    }

    if (should_drop) {
        WdxControlCakeDrop("cobalt", flow->LenPkts);
        /* Drop head packet */
        flow->Head = node->Next;
        if (!flow->Head) flow->Tail = NULL;
        flow->LenPkts--;
        if (flow->LenBytes >= node->AdjustedLen) {
            flow->LenBytes -= node->AdjustedLen;
        } else {
            flow->LenBytes = 0;
        }
        flow->Dropped++;
        flow->Drr.PacketsQueued = flow->LenPkts;
        c->TotalDropped++;
        c->Tins[tin].Drops++;
        c->MemUsageBytes -= sizeof(WDNP_CAKE_PKT_NODE);

        WdnpCobaltOnDequeue(&flow->Cobalt, now_ms, sojourn_ms, TRUE);
        /* Return the Relay cookie for this post-enqueue drop so its metadata
         * slot is released instead of leaking until the tracking table fills. */
        if (out_context_id) *out_context_id = node->ContextId;

        if (node->PktData) HeapFree(GetProcessHeap(), 0, node->PktData);
        HeapFree(GetProcessHeap(), 0, node);

        if (flow->LenPkts == 0) {
            if (host->TinActive[tin] > 0) host->TinActive[tin]--;
            if (c->Tins[tin].ActiveFlows > 0) c->Tins[tin].ActiveFlows--;
        }

        LeaveCriticalSection(&c->Lock);
        return 2;   /* dropped — caller must release ContextId */
    }

    /* Compute pacing delay */
    now_ns = cake_now_ns();
    pace_us = WdnpShaperModeComputePaceEx(&c->Shaper, node->AdjustedLen,
                                          now_ns, &pace_at_ns);

    /* Commit DRR++ serve */
    WdnpDrrFlowServed(&flow->Drr, node->AdjustedLen);
    WdnpDrrHostServed(&host->Drr, node->AdjustedLen);
    WdnpDrrTinServed(&c->Tins[tin].Drr, node->AdjustedLen);

    /* Remove from queue */
    flow->Head = node->Next;
    if (!flow->Head) flow->Tail = NULL;
    flow->LenPkts--;
    if (flow->LenBytes >= node->AdjustedLen) {
        flow->LenBytes -= node->AdjustedLen;
    } else {
        flow->LenBytes = 0;
    }
    flow->Dequeued++;
    flow->LastDequeueMs = now_ms;
    flow->Drr.PacketsQueued = flow->LenPkts;

    WdnpCobaltOnDequeue(&flow->Cobalt, now_ms, sojourn_ms, FALSE);

    /* Commit shaper TX */
    WdnpShaperModeCommitTx(&c->Shaper, node->AdjustedLen, now_ns);

    if (flow->LenPkts == 0) {
        if (host->TinActive[tin] > 0) host->TinActive[tin]--;
        if (c->Tins[tin].ActiveFlows > 0) c->Tins[tin].ActiveFlows--;
    }

    /* Output */
    *out_pkt = node->PktData;
    if (out_len) *out_len = node->PktLen;
    if (out_flow_hash) *out_flow_hash = node->FlowHash;
    if (out_pace_us) *out_pace_us = pace_us;
    if (out_context_id) *out_context_id = node->ContextId;
    if (out_pace_at_ns) *out_pace_at_ns = pace_at_ns;

    c->TotalDequeued++;
    if (pace_us > 0) c->TotalPaced++;
    c->Tins[tin].BytesSent += node->AdjustedLen;
    c->Tins[tin].PacketsSent++;
    c->MemUsageBytes -= sizeof(WDNP_CAKE_PKT_NODE);

    host->Bytes += node->AdjustedLen;
    host->Packets++;

    /* ★ PktData به caller منتقل شد — فقط node free میشه */
    HeapFree(GetProcessHeap(), 0, node);

    LeaveCriticalSection(&c->Lock);
    return 0;
}

/* Compatibility wrapper: legacy callers may omit context output. */
INT WdnpCakeDequeue(WDNP_CAKE *c, UINT8 **out_pkt, UINT32 *out_len,
                    UINT32 *out_flow_hash, UINT32 *out_pace_us, UINT64 now_ms)
{
    return WdnpCakeDequeueEx(c, out_pkt, out_len, out_flow_hash,
                             out_pace_us, NULL, NULL, now_ms);
}

/* ============================================================ */
/* Auto-cal: track IN/OUT peaks, lock at 90% of min peak       */
/* ============================================================ */
static VOID WdnpCakeAutoCalTick_Locked(WDNP_CAKE *c, UINT64 now_ms)
{
    UINT64 elapsed, bps_out, shaping, current;

    if (!c->Cfg.AutoCalibrate) return;
    if (c->AutoCal.LockedIn) return;

    if (c->AutoCal.WindowStartMs == 0) {
        c->AutoCal.WindowStartMs = now_ms;
        return;
    }

    elapsed = now_ms - c->AutoCal.WindowStartMs;
    if (elapsed < 200) return;

    bps_out = (c->AutoCal.WindowBytesOut * 8ULL * 1000ULL) / elapsed;

    if (bps_out > c->AutoCal.PeakOutBps) c->AutoCal.PeakOutBps = bps_out;

    /* ★ CAKE فقط OUT رو shape می‌کنه. PeakOut ملاکه. */
    if (c->AutoCal.PeakOutAt == 0 && c->AutoCal.PeakOutBps > 0) {
        c->AutoCal.PeakOutAt = now_ms;
    }

    /* ★ 60 ثانیه بعد از اولین peak، lock کن */
    if (c->AutoCal.PeakOutAt != 0 &&
        now_ms - c->AutoCal.PeakOutAt >= 60000) {

        shaping = c->AutoCal.PeakOutBps * 90 / 100;
        if (shaping < 2000000ULL)     shaping = 2000000ULL;
        if (shaping > 10000000000ULL) shaping = 10000000000ULL;

        current = c->Cfg.BandwidthBps;
        c->Cfg.BandwidthBps = shaping;
        WdnpShaperModeSetBandwidth(&c->Shaper, shaping);
        c->AutoCal.LockedIn = TRUE;
        c->AutoCal.LockedAt = now_ms;

        WdxControlLogAt(CC_LOG_INFO,
            "CAKE AUTOCAL LOCKED: OUT_peak=%llu shaping=%llu (was %llu)\n",
            (unsigned long long)c->AutoCal.PeakOutBps,
            (unsigned long long)shaping,
            (unsigned long long)current);
    }

    c->AutoCal.WindowStartMs  = now_ms;
    c->AutoCal.WindowBytesIn  = 0;
    c->AutoCal.WindowBytesOut = 0;
}

/* ============================================================ */
/* SECTION 15: Tick (periodic)                                 */
/* ============================================================ */

VOID WdnpCakeTick(WDNP_CAKE *c, UINT64 now_ms)
{
    UINT32 i;

    if (!c) return;
    if (!c->Cfg.Enabled) return;

    EnterCriticalSection(&c->Lock);

    /* Perturbation — reseed hash every 10s */
    if (now_ms - c->LastPerturbMs >= WDNP_CAKE_PERTURB_INTERVAL_MS) {
        c->Perturb = cake_rand(&c->PerturbSeed);
        c->LastPerturbMs = now_ms;
        WdxControlLogAt(CC_LOG_INFO,
            "CAKE perturbation: new seed=0x%08X\n", c->Perturb);
    }

    /* ACK budget window reset */
    if (now_ms - c->AckWindowStartMs >= 1000) {
        c->AckWindowStartMs = now_ms;
        c->AckBudgetRemaining = c->Cfg.AckBudgetPerSec ?
                                  c->Cfg.AckBudgetPerSec :
                                  WDNP_CAKE_ACK_BUDGET_DEFAULT;
    }

    /* Autorate-ingress */
    if (c->Autorate.Enabled) {
        if (now_ms - c->Autorate.LastUpdateMs >= WDNP_CAKE_AUTORATE_INTERVAL_MS) {
            UINT64 elapsed_ms = now_ms - c->Autorate.WindowStartMs;
            UINT64 measured_bps = 0;

            if (elapsed_ms > 0 && elapsed_ms >= WDNP_CAKE_AUTORATE_WINDOW_MS / 2) {
                measured_bps = (c->Autorate.BytesInWindow * 8ULL * 1000ULL) / elapsed_ms;
                c->Autorate.LastEstimateBps = measured_bps;
            }

            /* Apply headroom */
            if (measured_bps > 0) {
                UINT64 new_bw = (measured_bps * c->Autorate.HeadroomPct) / 100ULL;
                if (new_bw != c->Cfg.BandwidthBps) {
                    c->Cfg.BandwidthBps = new_bw;
                    WdnpShaperModeSetBandwidth(&c->Shaper, new_bw);
                }
            }

            /* Reset window */
            c->Autorate.WindowStartMs = now_ms;
            c->Autorate.BytesInWindow = 0;
            c->Autorate.LastUpdateMs = now_ms;
        }
    }

    /* Soft admission control — check each tin */
    {
        UINT64 interval_ms = 100;   /* 100ms interval */
        for (i = 0; i < WDNP_CAKE_TINS; i++) {
            WdnpDrrTinCheckAdmission(&c->Tins[i].Drr,
                                       c->Cfg.BandwidthBps,
                                       now_ms,
                                       (UINT32)interval_ms);
            c->Tins[i].Demoted = c->Tins[i].Drr.Demoted;
        }
    }

    /* Flow expiry — idle flows after 60s */
    for (i = 0; i < c->FlowSlots; i++) {
        WDNP_CAKE_FLOW *f = &c->Flows[i];
        if (!f->InUse) continue;
        if (f->LenPkts > 0) continue;
        if ((now_ms - f->LastEnqueueMs) < 60000) continue;

        ZeroMemory(f, sizeof(*f));
        f->NextActive = 0xFFFFFFFFu;
        f->PrevActive = 0xFFFFFFFFu;
        if (c->ActiveFlowCount > 0) c->ActiveFlowCount--;
    }

    /* Host expiry */
    for (i = 0; i < c->HostSlots; i++) {
        WDNP_CAKE_HOST *h = &c->Hosts[i];
        if (!h->InUse) continue;
        if (h->FlowCount > 0) continue;
        if ((now_ms - h->LastSeenMs) < 60000) continue;

        ZeroMemory(h, sizeof(*h));
        {
            UINT32 t;
            for (t = 0; t < WDNP_CAKE_TINS; t++) {
                h->TinHead[t] = 0xFFFFFFFFu;
                h->TinTail[t] = 0xFFFFFFFFu;
            }
        }
        if (c->ActiveHostCount > 0) c->ActiveHostCount--;
    }

        /* ★ Auto-cal tick */
    WdnpCakeAutoCalTick_Locked(c, now_ms);

    c->LastTickMs = now_ms;

    /* ★ CAKE stats every 5 seconds */
    {
        static UINT64 last_cake_dump_ms = 0;
        if (now_ms - last_cake_dump_ms >= 5000) {
            last_cake_dump_ms = now_ms;
            WdxControlCakeStats(
                c->TotalEnqueued,
                c->TotalDequeued,
                c->TotalDropped,
                c->TotalPaced,
                (UINT32)(c->MemUsageBytes / sizeof(WDNP_CAKE_PKT_NODE)),
                c->Cfg.BandwidthBps);
        }
    }

    LeaveCriticalSection(&c->Lock);
}

/* ============================================================ */
/* SECTION 16: Stats                                            */
/* ============================================================ */

VOID WdnpCakeGetStats(const WDNP_CAKE *c, WDNP_CAKE_STATS *out)
{
    UINT32 t;

    if (!c || !out) return;
    EnterCriticalSection((LPCRITICAL_SECTION)&c->Lock);
    ZeroMemory(out, sizeof(*out));

    out->Enqueued = c->TotalEnqueued;
    out->Dequeued = c->TotalDequeued;
    out->Dropped = c->TotalDropped;
    out->Marked = c->TotalMarked;
    out->Paced = c->TotalPaced;
    out->MemUsageKb = (UINT32)(c->MemUsageBytes / 1024);

    {
        UINT32 total_pkts = 0;
        UINT64 total_bytes = 0;
        UINT32 active_flows = 0;
        UINT32 active_hosts = 0;

        for (t = 0; t < c->FlowSlots; t++) {
            if (!c->Flows[t].InUse) continue;
            total_pkts += c->Flows[t].LenPkts;
            total_bytes += c->Flows[t].LenBytes;
            if (c->Flows[t].LenPkts > 0) active_flows++;
        }
        for (t = 0; t < c->HostSlots; t++) {
            if (c->Hosts[t].InUse && c->Hosts[t].FlowCount > 0) {
                active_hosts++;
            }
        }

        out->QueueLenPkts = total_pkts;
        out->QueueLenBytes = (UINT64)total_bytes;
        out->HostsActive = active_hosts;
        out->HostsTotal = c->ActiveHostCount;
        out->FlowsActive = active_flows;
        out->FlowsTotal = c->ActiveFlowCount;
        out->FlowsBacklog = active_flows;
        out->SparseFlows = c->SparseFlowCount;
        out->BulkFlows = c->BulkFlowCount;
    }

    for (t = 0; t < WDNP_CAKE_TINS; t++) {
        out->TinBytes[t] = c->Tins[t].BytesSent;
        out->TinPackets[t] = c->Tins[t].PacketsSent;
        out->TinDrops[t] = c->Tins[t].Drops;
        out->TinMarks[t] = c->Tins[t].Marks;
        out->TinFlows[t] = c->Tins[t].FlowCount;
        out->TinDemoted[t] = c->Tins[t].Demoted ? TRUE : FALSE;
    }

    out->AcksSeen = c->TotalAcksSeen;
    out->AcksFiltered = c->TotalAcksFiltered;
    out->AckBudgetRemaining = c->AckBudgetRemaining;

    out->CobaltDrops = c->TotalDropped;
    out->CobaltMarks = c->TotalMarked;
    out->BlueDropProb = 0;   /* per-flow, aggregate not tracked */

    out->DscpWashCount = c->TotalDscpWash;

    out->ConfiguredBwBps = c->Cfg.BandwidthBps;
    out->EffectiveBwBps = c->BbrBtlBwBps;
    out->CurrentRttMs = c->Cfg.RttMs;
    out->BufferbloatSeverity = c->BufferbloatSeverity;

    out->AutorateEstimateBps = c->Autorate.LastEstimateBps;
    out->AutorateEnabled = c->Autorate.Enabled ? TRUE : FALSE;
    LeaveCriticalSection((LPCRITICAL_SECTION)&c->Lock);
}

VOID WdnpCakeResetStats(WDNP_CAKE *c)
{
    UINT32 t;
    if (!c) return;

    EnterCriticalSection(&c->Lock);
    c->TotalEnqueued = 0;
    c->TotalDequeued = 0;
    c->TotalDropped = 0;
    c->TotalMarked = 0;
    c->TotalPaced = 0;
    c->TotalAcksSeen = 0;
    c->TotalAcksFiltered = 0;
    c->TotalDscpWash = 0;

    for (t = 0; t < WDNP_CAKE_TINS; t++) {
        c->Tins[t].BytesSent = 0;
        c->Tins[t].PacketsSent = 0;
        c->Tins[t].Drops = 0;
        c->Tins[t].Marks = 0;
    }
    LeaveCriticalSection(&c->Lock);
}

/* ============================================================ */
/* SECTION 17: Config setters                                  */
/* ============================================================ */

VOID WdnpCakeUpdateConfig(WDNP_CAKE *c, const WDNP_CAKE_CONFIG *cfg)
{
    if (!c || !cfg) return;
    EnterCriticalSection(&c->Lock);
    c->Cfg = *cfg;
    WdnpShaperModeSetBandwidth(&c->Shaper, c->Cfg.BandwidthBps);
    LeaveCriticalSection(&c->Lock);
}

VOID WdnpCakeSetBandwidth(WDNP_CAKE *c, UINT64 bps)
{
    if (!c) return;
    EnterCriticalSection(&c->Lock);
    /* ★ اگه autocal قفل شده، override نکن — CAKE خودش صاحب rate هست */
    if (c->AutoCal.LockedIn) {
        LeaveCriticalSection(&c->Lock);
        return;
    }
    c->Cfg.BandwidthBps = bps;
    WdnpShaperModeSetBandwidth(&c->Shaper, bps);
    LeaveCriticalSection(&c->Lock);
}

VOID WdnpCakeSetBufferbloatSeverity(WDNP_CAKE *c, UINT8 severity)
{
    if (!c) return;
    InterlockedExchange64(&c->Cfg.BufferbloatSeverity, (LONG64)severity);
    EnterCriticalSection(&c->Lock);
    c->BufferbloatSeverity = severity > 100 ? 100 : severity;
    LeaveCriticalSection(&c->Lock);
}

VOID WdnpCakeSetBbrBtlBw(WDNP_CAKE *c, UINT64 btl_bw_bps)
{
    if (!c) return;
    InterlockedExchange64(&c->Cfg.BbrBtlBwBps, (LONG64)btl_bw_bps);
    EnterCriticalSection(&c->Lock);
    c->BbrBtlBwBps = btl_bw_bps;
	
	    /* ★ اگه autocal قفل شده، BBR دیگه override نکنه */
    if (c->AutoCal.LockedIn) {
        LeaveCriticalSection(&c->Lock);
        return;
    }

    /* ★ FIX: BBR's BtlBw is the real bottleneck. Apply it with:
     *
     *   1. 80% safety headroom (BBR can overshoot by 10-25%)
     *   2. EMA smoothing (70% old + 30% new) — avoid oscillation
     *   3. 5% dead-band — ignore tiny changes
     *   4. Range clamp — 2 Mbps to 10 Gbps
     *
     * The previous code computed new_bw but then did `(VOID)new_bw;`
     * and never applied it. So CAKE used the config value forever.
     * On a link weaker than config, this caused bufferbloat upstream
     * (ISP router buffer fills, drops packets before CAKE sees them).
     */
    if (btl_bw_bps > 1000000 /* 1 Mbps */) {
        UINT64 target  = (btl_bw_bps * 80) / 100;
        UINT64 current = c->Cfg.BandwidthBps;
        UINT64 smoothed;

        if (current == 0) {
            smoothed = target;
        } else {
            smoothed = (current * 7 + target * 3) / 10;
        }

        if (smoothed < 2000000)         smoothed = 2000000;
        if (smoothed > 10000000000ULL)  smoothed = 10000000000ULL;

        if (smoothed > current + current / 20 ||
            smoothed < current - current / 20) {

            c->Cfg.BandwidthBps = smoothed;
            WdnpShaperModeSetBandwidth(&c->Shaper, smoothed);
            WdxControlLogAt(CC_LOG_INFO,
                "CAKE auto-tune: BBR=%llu → shaping=%llu (was %llu)\n",
                (unsigned long long)btl_bw_bps,
                (unsigned long long)smoothed,
                (unsigned long long)current);
        }
    }
    LeaveCriticalSection(&c->Lock);
}

/* ============================================================ */
/* SECTION 18: Tin configuration                               */
/* ============================================================ */

VOID WdnpCakeDefaultTinPriorities(WDNP_CAKE *c)
{
    UINT32 i;
    static const UINT8 prio[8] = { 7, 3, 4, 5, 2, 0, 6, 6 };

    if (!c) return;
    EnterCriticalSection(&c->Lock);
    for (i = 0; i < WDNP_CAKE_TINS; i++) {
        c->Tins[i].Priority = prio[i];
    }
    LeaveCriticalSection(&c->Lock);
}

BOOL WdnpCakeSetTinPriority(WDNP_CAKE *c, UINT8 tin, UINT8 priority)
{
    if (!c || tin >= WDNP_CAKE_TINS) return FALSE;
    if (priority > 7) priority = 7;
    EnterCriticalSection(&c->Lock);
    c->Tins[tin].Priority = priority;
    LeaveCriticalSection(&c->Lock);
    return TRUE;
}

BOOL WdnpCakeSetTinWeight(WDNP_CAKE *c, UINT8 tin, UINT32 weight)
{
    if (!c || tin >= WDNP_CAKE_TINS) return FALSE;
    if (weight == 0) weight = 1;
    EnterCriticalSection(&c->Lock);
    c->Tins[tin].Weight = weight;
    c->Tins[tin].EffectiveWeight = weight;
    c->Tins[tin].Drr.Weight = weight;
    c->Tins[tin].Drr.EffectiveWeight = weight;
    LeaveCriticalSection(&c->Lock);
    return TRUE;
}

BOOL WdnpCakeSetTinBandwidthThreshold(WDNP_CAKE *c, UINT8 tin, UINT32 pct)
{
    if (!c || tin >= WDNP_CAKE_TINS) return FALSE;
    if (pct > 100) pct = 100;
    EnterCriticalSection(&c->Lock);
    c->Tins[tin].BandwidthThresholdPct = pct;
    c->Tins[tin].Drr.BandwidthThresholdPct = pct;
    LeaveCriticalSection(&c->Lock);
    return TRUE;
}

/* ============================================================ */
/* SECTION 19: Helpers (exposed)                               */
/* ============================================================ */

UINT32 WdnpCakeComputeHostQuantum(UINT64 bw_bps, UINT32 hosts, UINT32 rtt_ms)
{
    UINT64 bytes_per_ms;
    UINT64 bdp;
    UINT32 q;

    if (hosts == 0) hosts = 1;
    if (rtt_ms == 0) rtt_ms = 100;
    if (bw_bps == 0) return WDNP_CAKE_DEFAULT_HOST_QUANTUM;

    bytes_per_ms = (bw_bps / 8ULL) / 1000ULL;
    bdp = bytes_per_ms * (UINT64)rtt_ms;
    q = (UINT32)(bdp / hosts);

    if (q < WDNP_CAKE_MIN_QUANTUM) q = WDNP_CAKE_MIN_QUANTUM;
    if (q > WDNP_CAKE_MAX_QUANTUM) q = WDNP_CAKE_MAX_QUANTUM;
    return q;
}

UINT32 WdnpCakeComputeFlowQuantum(UINT64 bw_bps, UINT32 flows, UINT32 rtt_ms)
{
    UINT64 bytes_per_ms;
    UINT64 bdp;
    UINT32 q;

    if (flows == 0) flows = 1;
    if (rtt_ms == 0) rtt_ms = 100;
    if (bw_bps == 0) return WDNP_CAKE_DEFAULT_FLOW_QUANTUM;

    bytes_per_ms = (bw_bps / 8ULL) / 1000ULL;
    bdp = bytes_per_ms * (UINT64)rtt_ms;
    q = (UINT32)(bdp / flows);

    if (q < WDNP_CAKE_MIN_QUANTUM) q = WDNP_CAKE_MIN_QUANTUM;
    if (q > WDNP_CAKE_MAX_QUANTUM) q = WDNP_CAKE_MAX_QUANTUM;
    return q;
}

/* ============================================================ */
/* SECTION 20: JSON dump                                        */
/* ============================================================ */

#define CAKE_JSON_CAP  2048

char *WdnpCakeStatsJson(const WDNP_CAKE *c)
{
    char *buf;
    int n;
    WDNP_CAKE_STATS s;

    if (!c) return NULL;

    WdnpCakeGetStats(c, &s);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, CAKE_JSON_CAP);
    if (!buf) return NULL;

    n = _snprintf_s(buf, CAKE_JSON_CAP, _TRUNCATE,
        "{"
        "\"enqueued\":%llu,\"dequeued\":%llu,\"dropped\":%llu,\"marked\":%llu,\"paced\":%llu,"
        "\"queue_len_pkts\":%u,\"queue_len_bytes\":%llu,\"mem_usage_kb\":%u,"
        "\"hosts_active\":%u,\"hosts_total\":%u,"
        "\"flows_active\":%u,\"flows_total\":%u,\"flows_backlog\":%u,"
        "\"sparse_flows\":%u,\"bulk_flows\":%u,"
        "\"acks_seen\":%llu,\"acks_filtered\":%llu,\"ack_budget_remaining\":%u,"
        "\"configured_bw_bps\":%llu,\"effective_bw_bps\":%llu,"
        "\"current_rtt_ms\":%u,\"bufferbloat_severity\":%u,"
        "\"autorate_estimate_bps\":%llu,\"autorate_enabled\":%s"
        "}",
        (unsigned long long)s.Enqueued,
        (unsigned long long)s.Dequeued,
        (unsigned long long)s.Dropped,
        (unsigned long long)s.Marked,
        (unsigned long long)s.Paced,
        s.QueueLenPkts,
        (unsigned long long)s.QueueLenBytes,
        s.MemUsageKb,
        s.HostsActive, s.HostsTotal,
        s.FlowsActive, s.FlowsTotal, s.FlowsBacklog,
        s.SparseFlows, s.BulkFlows,
        (unsigned long long)s.AcksSeen,
        (unsigned long long)s.AcksFiltered,
        s.AckBudgetRemaining,
        (unsigned long long)s.ConfiguredBwBps,
        (unsigned long long)s.EffectiveBwBps,
        s.CurrentRttMs, s.BufferbloatSeverity,
        (unsigned long long)s.AutorateEstimateBps,
        s.AutorateEnabled ? "true" : "false");

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* SECTION 21: Presets                                          */
/* ============================================================ */

static void cake_cfg_defaults(WDNP_CAKE_CONFIG *cfg)
{
    UINT32 i;

    if (!cfg) return;
    ZeroMemory(cfg, sizeof(*cfg));

    cfg->MaxFlows = WDNP_CAKE_DEFAULT_FLOWS;
    cfg->MaxHosts = WDNP_CAKE_DEFAULT_HOSTS;
    cfg->FlowLimit = WDNP_CAKE_DEFAULT_FLOW_LIMIT;
    cfg->HostLimit = WDNP_CAKE_DEFAULT_HOST_LIMIT;
    cfg->FlowQuantum = WDNP_CAKE_DEFAULT_FLOW_QUANTUM;
    cfg->HostQuantum = WDNP_CAKE_DEFAULT_HOST_QUANTUM;
    cfg->MemLimitKb = WDNP_CAKE_DEFAULT_MEMLIMIT_KB;

    cfg->DiffservMode = WDNP_CAKE_DIFFSERV_3TIN;
    cfg->IsolationMode = WDNP_CAKE_ISO_TRIPLE;
    cfg->NatMode = WDNP_CAKE_NAT_OFF;
    cfg->AckFilterMode = WDNP_CAKE_ACKFILTER_ACKS;

    cfg->CobaltTargetMs = WDNP_CAKE_COBALT_TARGET_MS;
    cfg->CobaltIntervalMs = WDNP_CAKE_COBALT_INTERVAL_MS;
    cfg->EcnEnabled = TRUE;

    cfg->BandwidthBps = 0;
    cfg->RttMs = 100;
    cfg->AutorateIngress = FALSE;

    cfg->OverheadBytes = WDNP_CAKE_OH_NONE;
    cfg->PtmMode = WDNP_CAKE_PTM_OFF;
    cfg->EnableMpu = TRUE;
    cfg->MpuBytes = 64;
    cfg->SplitGso = FALSE;

    cfg->AckBudgetPerSec = WDNP_CAKE_ACK_BUDGET_DEFAULT;
    cfg->WashDscp = FALSE;
    cfg->FwmarkMask = 0;
    cfg->Enabled = TRUE;

    (VOID)i;
}

VOID WdnpCakePresetHome(WDNP_CAKE_CONFIG *cfg)
{
    if (!cfg) return;
    cake_cfg_defaults(cfg);
    cfg->MaxFlows = 512;
    cfg->MaxHosts = 64;
    cfg->DiffservMode = WDNP_CAKE_DIFFSERV_3TIN;
    cfg->IsolationMode = WDNP_CAKE_ISO_HOST_FLOW;
    cfg->NatMode = WDNP_CAKE_NAT_INGRESS;
    cfg->AckFilterMode = WDNP_CAKE_ACKFILTER_ACKS;
    cfg->CobaltTargetMs = 5;
    cfg->CobaltIntervalMs = 100;
    cfg->OverheadBytes = WDNP_CAKE_OH_ETHERNET;
    cfg->BandwidthBps = 0;
}

VOID WdnpCakePresetGaming(WDNP_CAKE_CONFIG *cfg)
{
    if (!cfg) return;
    cake_cfg_defaults(cfg);
    cfg->MaxFlows = 1024;
    cfg->MaxHosts = 128;
    cfg->DiffservMode = WDNP_CAKE_DIFFSERV_8TIN;
    cfg->IsolationMode = WDNP_CAKE_ISO_TRIPLE;
    cfg->NatMode = WDNP_CAKE_NAT_INGRESS;
    cfg->AckFilterMode = WDNP_CAKE_ACKFILTER_ACKS_AGGR;
    cfg->CobaltTargetMs = 3;
    cfg->CobaltIntervalMs = 50;
    cfg->EcnEnabled = TRUE;
    cfg->EnableMpu = TRUE;
    cfg->MpuBytes = 64;
    cfg->OverheadBytes = WDNP_CAKE_OH_ETHERNET;
}

VOID WdnpCakePresetLowLatency(WDNP_CAKE_CONFIG *cfg)
{
    if (!cfg) return;
    cake_cfg_defaults(cfg);
    cfg->CobaltTargetMs = 2;
    cfg->CobaltIntervalMs = 50;
    cfg->FlowQuantum = 512;
    cfg->HostQuantum = 512;
    cfg->DiffservMode = WDNP_CAKE_DIFFSERV_8TIN;
    cfg->IsolationMode = WDNP_CAKE_ISO_HOST_FLOW;
    cfg->AckFilterMode = WDNP_CAKE_ACKFILTER_ACKS_AGGR;
}

VOID WdnpCakePresetStreaming(WDNP_CAKE_CONFIG *cfg)
{
    if (!cfg) return;
    cake_cfg_defaults(cfg);
    cfg->CobaltTargetMs = 15;
    cfg->CobaltIntervalMs = 200;
    cfg->FlowQuantum = 3000;
    cfg->HostQuantum = 3000;
    cfg->AckFilterMode = WDNP_CAKE_ACKFILTER_ACKS_AGGR;
    cfg->DiffservMode = WDNP_CAKE_DIFFSERV_4TIN;
}

VOID WdnpCakePresetMobile(WDNP_CAKE_CONFIG *cfg)
{
    if (!cfg) return;
    cake_cfg_defaults(cfg);
    cfg->CobaltTargetMs = 10;
    cfg->CobaltIntervalMs = 100;
    cfg->NatMode = WDNP_CAKE_NAT_INGRESS;
    cfg->IsolationMode = WDNP_CAKE_ISO_HOST_FLOW;
    cfg->OverheadBytes = -40;   /* LTE/5G overhead */
    cfg->AutorateIngress = TRUE;
}

/* ============================================================ */
/* End of windivert_np_cake.c                                    */
/* ============================================================ */
