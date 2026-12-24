/*
 * windivert_np_core.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "windivert_np_core.h"
#include "windivert_np_gameflow.h"
#include "windivert_mt.h"

extern BOOL WinDivertMtGetLatencyTelemetryStatsInternal(
    WINDIVERT_MT_LATENCY_STATS *out);

extern BOOL WinDivertRelayGetQueueParamStats(UINT32 *set_ok_mask,
                                              UINT32 *readback_ok_mask,
                                              UINT64 *actual_values,
                                              UINT32 value_count);
/* ★★ REMOVED: #include "windivert_cake.h" — CAKE is now in NP layer (windivert_np_cake.h) */
#include "config/windivert_control_center.h"
#include "windivert_np_fragment.h"
#include "windivert_np_ipv6_parse.h"

/* Relay-owned dequeue consumer must be live before CAKE takes packet ownership. */
extern BOOL WinDivertNpQueueConsumerEnabled(VOID);

extern VOID   WdnpZero(PVOID p, SIZE_T n);
extern VOID   WdnpCopy(PVOID d, const VOID *s, SIZE_T n);
extern UINT64 WdnpNowMs(VOID);
extern UINT32 WdnpBe32(const UINT8 *p);
extern UINT16 WdnpBe16(const UINT8 *p);
extern VOID   WdnpWbe32(UINT8 *p, UINT32 v);
extern VOID   WdnpWbe16(UINT8 *p, UINT16 v);
extern UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *a);
extern BOOL   WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b);

/* ============================================================ */
/* ★★ Adaptive Rollback helpers                                  */
/* ============================================================ */

static VOID npcore_rollback_restore(VOID *ctx, const WDNP_RB_SNAPSHOT *snap)
{
    WDNP_CORE *c = (WDNP_CORE *)ctx;
    if (!c || !snap) return;

    EnterCriticalSection(&c->Adaptive.Lock);
    c->Adaptive.Output.FecRatio      = (UINT8)snap->OldFecRatio;
    c->Adaptive.Output.AckFrequency  = snap->OldAckFrequency;
    c->Adaptive.Output.DscpValue     = snap->OldDscpValue;
    c->Adaptive.Output.QueueTargetMs = snap->OldQueueTargetMs;
    c->Adaptive.Output.PacingRateBps = snap->OldPacingRateBps;
    LeaveCriticalSection(&c->Adaptive.Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "ADAPTIVE rollback applied: fec=%u dscp=%u queue=%ums\n",
        (unsigned)snap->OldFecRatio,
        (unsigned)snap->OldDscpValue,
        (unsigned)snap->OldQueueTargetMs);
}

static VOID npcore_adaptive_prechange(VOID *ctx, const char *reason)
{
    WDNP_CORE *c = (WDNP_CORE *)ctx;
    WDNP_RB_SNAPSHOT snap;
    UINT32 slot_id;
    double rtt = 0, jit = 0, loss = 0;

    if (!c || !c->Cfg.RollbackCfg.Enabled) return;

    /* اگه یه slot قبلی pending داره، بذار تصمیمش رو بگیره */
    if (c->AdaptiveRollbackSlotId != 0) {
        WDNP_RB_STATE st = WdnpRollbackGetState(&c->Rollback,
                                                  c->AdaptiveRollbackSlotId);
        if (st == WDNP_RB_STATE_PENDING) {
            /* هنوز در حال ارزیابیه — صبر کن */
            return;
        }
        c->AdaptiveRollbackSlotId = 0;
    }

    WdnpZero(&snap, sizeof(snap));

    EnterCriticalSection(&c->Adaptive.Lock);
    snap.OldFecRatio      = c->Adaptive.Output.FecRatio;
    snap.OldAckFrequency  = c->Adaptive.Output.AckFrequency;
    snap.OldDscpValue     = c->Adaptive.Output.DscpValue;
    snap.OldQueueTargetMs = c->Adaptive.Output.QueueTargetMs;
    snap.OldPacingRateBps = c->Adaptive.Output.PacingRateBps;
    LeaveCriticalSection(&c->Adaptive.Lock);

    WdnpRttGetAggregate(&c->Rtt, &rtt, &jit, &loss);
    snap.BaselineRttUs    = rtt * 1000.0;
    snap.BaselineJitterUs = jit * 1000.0;
    snap.BaselineLossPct  = loss * 100.0;
    snap.BaselineScore    = WdnpCongestionFusionGetScore(&c->Fusion);
    snap.SnapshotMs       = WdnpNowMs();

    slot_id = WdnpRollbackBeginChange(&c->Rollback,
                                       reason ? reason : "adaptive_change",
                                       WDNP_RB_TYPE_COMBINED,
                                       &snap,
                                       npcore_rollback_restore,
                                       c,
                                       10000ULL);   /* 10s ارزیابی */

    if (slot_id != 0) {
        c->AdaptiveRollbackSlotId = slot_id;
        c->AdaptiveLastSnapshot   = snap;
    }
}

/* ============================================================ */
/* Parse IPv4 / IPv6                                             */
/* ============================================================ */

BOOL WdnpCoreParseIpv4(const UINT8 *raw, UINT len,
                        UINT    *out_ihl,
                        UINT    *out_l4_off,
                        UINT8   *out_proto,
                        UINT32  *out_src_ip,
                        UINT32  *out_dst_ip,
                        UINT16  *out_src_port,
                        UINT16  *out_dst_port)
{
    UINT ihl;
    UINT8 proto;
    UINT32 s_ip, d_ip;
    UINT16 sp = 0, dp = 0;
    UINT l4_off;

    if (!raw || len < 20) return FALSE;
    if ((raw[0] >> 4) != 4) return FALSE;

    ihl = (UINT)(raw[0] & 0x0F) * 4u;
    if (ihl < 20 || len < ihl) return FALSE;

    proto = raw[9];
    s_ip  = WdnpBe32(raw + 12);
    d_ip  = WdnpBe32(raw + 16);
    l4_off = ihl;

    if (proto == 6u || proto == 17u) {
        if (len < ihl + 4u) return FALSE;
        sp = WdnpBe16(raw + ihl);
        dp = WdnpBe16(raw + ihl + 2);
    }

    if (out_ihl)      *out_ihl = ihl;
    if (out_l4_off)   *out_l4_off = l4_off;
    if (out_proto)    *out_proto = proto;
    if (out_src_ip)   *out_src_ip = s_ip;
    if (out_dst_ip)   *out_dst_ip = d_ip;
    if (out_src_port) *out_src_port = sp;
    if (out_dst_port) *out_dst_port = dp;
    return TRUE;
}

BOOL WdnpCoreParseIpv6(const UINT8 *raw, UINT len,
                        UINT    *out_l4_off,
                        UINT8   *out_proto,
                        UINT8   *out_src_ip,
                        UINT8   *out_dst_ip,
                        UINT16  *out_src_port,
                        UINT16  *out_dst_port)
{
    WDNP_IPV6_PARSE_RESULT parsed;

    if (!WdnpIpv6ParseL3(raw, (UINT32)len,
                         WDNP_IPV6_MAX_EXT_HEADERS, &parsed))
        return FALSE;

    if (out_l4_off)   *out_l4_off = (UINT)parsed.L4Offset;
    if (out_proto)    *out_proto = parsed.Protocol;
    if (out_src_ip)   WdnpCopy(out_src_ip, parsed.SrcIP, 16u);
    if (out_dst_ip)   WdnpCopy(out_dst_ip, parsed.DstIP, 16u);
    if (out_src_port) *out_src_port = parsed.SrcPort;
    if (out_dst_port) *out_dst_port = parsed.DstPort;
    return TRUE;
}

/* ============================================================ */
/* IPv4 checksum                                                 */
/* ============================================================ */

static VOID npcore_recalc_ipv4_checksum(UINT8 *raw, UINT ihl)
{
    UINT32 sum = 0;
    UINT i;

    raw[10] = 0;
    raw[11] = 0;

    for (i = 0; i + 1 < ihl; i += 2) {
        sum += ((UINT32)raw[i] << 8) | (UINT32)raw[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);

    {
        UINT16 cs = (UINT16)(~sum);
        raw[10] = (UINT8)(cs >> 8);
        raw[11] = (UINT8)(cs);
    }
}

/* Recompute the TCP checksum for a complete, unfragmented IPv4 packet.
 * MSS option edits change the TCP segment, so fixing only the IPv4 header
 * checksum is not sufficient. Callers must reject fragments first. */
static VOID npcore_recalc_tcp4_checksum(UINT8 *raw, UINT ihl,
                                         UINT ip_total_len)
{
    UINT32 sum = 0;
    UINT tcp_len;
    UINT i;
    UINT16 cs;

    if (!raw || ihl < 20 || ip_total_len < ihl + 20)
        return;

    tcp_len = ip_total_len - ihl;
    raw[ihl + 16] = 0;
    raw[ihl + 17] = 0;

    /* IPv4 pseudo-header: source, destination, zero/protocol, TCP length. */
    for (i = 12; i < 20; i += 2)
        sum += ((UINT32)raw[i] << 8) | raw[i + 1];
    sum += 6u;
    sum += tcp_len;

    for (i = 0; i + 1 < tcp_len; i += 2) {
        sum += ((UINT32)raw[ihl + i] << 8) | raw[ihl + i + 1];
    }
    if (tcp_len & 1u)
        sum += (UINT32)raw[ihl + tcp_len - 1] << 8;

    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);

    cs = (UINT16)(~sum);
    raw[ihl + 16] = (UINT8)(cs >> 8);
    raw[ihl + 17] = (UINT8)cs;
}

/* ============================================================ */
/* ★★ Gateway helpers — direction detection + dedup seq           */
/* ============================================================ */

static BOOL npcore_is_private_ip(UINT32 ip)
{
    UINT8 b0 = (UINT8)((ip >> 24) & 0xFF);
    UINT8 b1 = (UINT8)((ip >> 16) & 0xFF);
    if (b0 == 10) return TRUE;
    if (b0 == 172 && b1 >= 16 && b1 <= 31) return TRUE;
    if (b0 == 192 && b1 == 168) return TRUE;
    if (b0 == 127) return TRUE;
    if (b0 == 169 && b1 == 254) return TRUE;
    return FALSE;
}

/*
 * روی Gateway: src=private → C2S، src=public → S2C
 */
static VOID npcore_sanitize_unsupported_features(WDNP_CONFIG *cfg)
{
    if (!cfg) return;

    if (cfg->EnableCoalescingControl) {
        WdxControlLogAt(CC_LOG_INFO,
            "NP coalescing disabled: no datagram-preserving Relay batch reinject path.\n");
        cfg->EnableCoalescingControl = FALSE;
    }
    if (cfg->EnableFec || cfg->CoreOnly.UdpEnableFec) {
        WdxControlLogAt(CC_LOG_INFO,
            "NP FEC disabled: parity output has no verified Relay send/peer decode contract.\n");
        cfg->EnableFec = FALSE;
        cfg->CoreOnly.UdpEnableFec = FALSE;
    }
}

static WDNP_TCPI_DIR npcore_detect_direction(const WDNP_FLOW_KEY *k)
{
    if (k->Family == 4) {
        BOOL src_priv = npcore_is_private_ip(k->SrcIP[0]);
        BOOL dst_priv = npcore_is_private_ip(k->DstIP[0]);
        if (src_priv && !dst_priv) return WDNP_TCPI_DIR_C2S;
        if (!src_priv && dst_priv) return WDNP_TCPI_DIR_S2C;
    }
    return WDNP_TCPI_DIR_C2S;
}

/* Atomic max for the observer's monotonic interval high-water marks. */
static VOID npcore_atomic_max64(volatile LONG64 *target, UINT64 value)
{
    LONG64 seen;
    if (!target || value > 0x7FFFFFFFFFFFFFFFULL) return;
    do {
        seen = InterlockedCompareExchange64(target, 0, 0);
        if ((UINT64)seen >= value) return;
    } while (InterlockedCompareExchange64(target, (LONG64)value, seen) != seen);
}

static UINT64 npcore_game_ewma(UINT64 previous, UINT64 sample, UINT32 alpha)
{
    UINT64 a = alpha;
    return (a * sample + (1000ULL - a) * previous + 500ULL) / 1000ULL;
}

/* Atomic compare-exchange update of a 64-bit EWMA counter shared across
 * flows. Concurrency-safe: multiple flows may update the global aggregate
 * simultaneously; the CAS loop retries on contention. Measurement only —
 * does not influence packet forwarding. First sample (prev==0) seeds the
 * EWMA with the sample directly, mirroring per-flow first-sample behavior. */
static VOID npcore_atomic_ewma_update64(volatile LONG64 *target,
                                         UINT64 sample, UINT32 alpha)
{
    UINT64 new_val, prev;
    LONG64 seen;
    do {
        seen = InterlockedCompareExchange64(target, 0, 0);
        prev = (UINT64)seen;
        new_val = (prev == 0) ? sample : npcore_game_ewma(prev, sample, alpha);
        if (new_val == prev) return;
    } while (InterlockedCompareExchange64(target, (LONG64)new_val, seen) != seen);
}

/* Mirror a per-flow timing sample into the global aggregate counters so
 * downstream consumers (Adaptive, Shaper, stats) can read network-wide
 * game timing without holding any per-flow lock. Jitter deviation is
 * computed against the current global interval EWMA. */
static VOID npcore_global_game_timing_apply(volatile LONG64 *iv_ewma,
                                             volatile LONG64 *jit_ewma,
                                             UINT64 delta,
                                             UINT32 iv_alpha_pm,
                                             UINT32 jit_alpha_pm)
{
    UINT64 g_prev_iv = (UINT64)InterlockedCompareExchange64(iv_ewma, 0, 0);
    UINT64 g_dev = (g_prev_iv == 0) ? 0 :
                   ((delta > g_prev_iv) ? delta - g_prev_iv : g_prev_iv - delta);
    npcore_atomic_ewma_update64(iv_ewma, delta, iv_alpha_pm);
    if (g_dev > 0)
        npcore_atomic_ewma_update64(jit_ewma, g_dev, jit_alpha_pm);
}

/*
 * ★★ dedup seq: TCP از seq واقعی، UDP از hash payload
 */
static BOOL npcore_compute_dedup_seq(const UINT8 *raw, UINT len,
                                       UINT l4_off, UINT8 proto,
                                       UINT16 sp, UINT16 dp,
                                       UINT64 *out_seq)
{
    if (!raw || !out_seq) return FALSE;

    if (proto == WDNP_IPPROTO_TCP && l4_off + 20 <= len) {
        const UINT8 *tcp = raw + l4_off;
        UINT tcp_hlen = ((tcp[12] >> 4) & 0x0F) * 4u;
        if (tcp_hlen < 20) tcp_hlen = 20;
        UINT payload_off = l4_off + tcp_hlen;
        if (payload_off < len) {
            *out_seq = (UINT64)WdnpBe32(tcp + 4);
            return TRUE;
        }
        return FALSE;
    }
    if (proto == WDNP_IPPROTO_UDP && l4_off + 8u <= len) {
        UINT payload_off = l4_off + 8u;
        if (payload_off < len) {
            UINT32 h = 2166136261u;
            UINT i;
            for (i = payload_off; i < len; i++) {
                h ^= raw[i];
                h *= 16777619u;
            }
            *out_seq = ((UINT64)h << 16) | ((UINT64)sp ^ (UINT64)dp);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

/* ============================================================ */
/* Queue ACK                                                     */
/* ============================================================ */

static VOID npcore_queue_ack(WDNP_CORE *c,
                              const WDNP_FLOW_KEY *k,
                              UINT64 ack_seq)
{
    WDNP_ACK_PACKET *slot;
    UINT8 *payload;
    UINT   payload_len;

    /* Build first: allocation failure must not evict a valid queued ACK. */
    payload = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, 10);
    if (!payload) return;

    payload_len = WdnpReliabilityBuildAck(k, ack_seq, payload, 10);
    if (payload_len == 0) {
        HeapFree(GetProcessHeap(), 0, payload);
        return;
    }

    if (c->PendingAckCount >= WDNP_CORE_MAX_PENDING_ACKS) {
        if (c->PendingAcks[0].Payload)
            HeapFree(GetProcessHeap(), 0, c->PendingAcks[0].Payload);
        WdnpCopy(&c->PendingAcks[0], &c->PendingAcks[1],
                 sizeof(WDNP_ACK_PACKET) * (WDNP_CORE_MAX_PENDING_ACKS - 1));
        c->PendingAckCount--;
    }

    slot = &c->PendingAcks[c->PendingAckCount++];
    slot->SrcIP      = k->DstIP[0];
    slot->SrcPort    = k->DstPort;
    slot->DstIP      = k->SrcIP[0];
    slot->DstPort    = k->SrcPort;
    slot->Payload    = payload;
    slot->PayloadLen = payload_len;
}

/* ============================================================ */
/* Feed adaptive brain from RTT aggregate                        */
/* ============================================================ */

static VOID npcore_feed_adaptive(WDNP_CORE *c, UINT64 now_ms)
{
    double agg_rtt = 0.0, agg_jitter = 0.0, agg_loss = 0.0;

    (VOID)now_ms;

    if (!c || !c->Cfg.RttTracker.Enabled) return;

    WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jitter, &agg_loss);

    EnterCriticalSection(&c->Adaptive.Lock);
    c->Adaptive.Input.RttMean    = agg_rtt;
    c->Adaptive.Input.RttJitter  = agg_jitter;
    c->Adaptive.Input.LossRate   = agg_loss;
    if (agg_loss > 0.0) {
        c->Adaptive.Input.LossRate1m = agg_loss;
    }
    c->Adaptive.Input.ActiveFlows = WdnpFlowCount(&c->Flows);
    LeaveCriticalSection(&c->Adaptive.Lock);
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpCoreInit(WDNP_CORE *c, const char *config_path)
{
    if (!c) return FALSE;

    WdnpZero(c, sizeof(*c));

    if (!WinDivertNpConfigLoad(&c->Cfg, config_path)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] config load failed; GameBubble initialization was not reached.\\n");
        return FALSE;
    }

    npcore_sanitize_unsupported_features(&c->Cfg);

    if (!c->Cfg.Enabled) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] configuration loaded with Enabled=0; GameBubble initialization was not reached.\\n");
        return FALSE;
    }

    if (c->Cfg.EnablePacing && !c->Cfg.CakeNpCfg.Enabled) {
        WdxControlLogAt(CC_LOG_INFO,
            "NP pacing requested without CakeNp; no packet scheduler is active. "
            "Enable CakeNp with a measured link rate for real pacing.\n");
    }

    InitializeCriticalSection(&c->Lock);

    /* ---- موجود ---- */
    if (!WdnpFlowTableInit(&c->Flows, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] FlowTable initialization failed; GameBubble may not be reached.\\n");
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpAckTrackerInit(&c->AckTracker, &c->Cfg, &c->Flows)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] AckTracker initialization failed; GameBubble may not be reached.\\n");
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpReliabilityInit(&c->Reliability, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Reliability initialization failed; GameBubble may not be reached.\\n");
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpCoalesceInit(&c->Coalesce, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Coalesce initialization failed; GameBubble may not be reached.\\n");
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpFloodGuardInit(&c->FloodGuard, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] FloodGuard initialization failed; GameBubble may not be reached.\\n");
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpMtuInit(&c->Mtu, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Mtu initialization failed; GameBubble may not be reached.\\n");
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpNoDelayInit(&c->NoDelay, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] NoDelay initialization failed; GameBubble may not be reached.\\n");
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }

    /* ---- ★ جدید ---- */
    if (!WdnpRttInit(&c->Rtt, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Rtt initialization failed; GameBubble may not be reached.\\n");
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpProcInit(&c->Proc, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Proc initialization failed; GameBubble may not be reached.\\n");
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpDedupInit(&c->Dedup, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Dedup initialization failed; GameBubble may not be reached.\\n");
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpAdaptiveInit(&c->Adaptive, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Adaptive initialization failed; GameBubble may not be reached.\\n");
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpBbrInit(&c->Bbr, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Bbr initialization failed; GameBubble may not be reached.\\n");
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpEcnInit(&c->Ecn, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Ecn initialization failed; GameBubble may not be reached.\\n");
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpQueueInit(&c->Queue, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Queue initialization failed; GameBubble may not be reached.\\n");
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }

    /* ============================================================ */
    /* ★★ Extended modules — Init (به ترتیب وابستگی)                */
    /* ============================================================ */

    if (!WdnpPoolInit(&c->Pool)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Pool initialization failed; GameBubble may not be reached.\\n");
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }

    /* ★★ Pool رو در success path وصل کن */
    WdnpReliabilitySetPool(&c->Reliability, &c->Pool);
    WdnpCoalesceSetPool(&c->Coalesce, &c->Pool);


    if (!WdnpPathTraceInit(&c->PathTrace, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] PathTrace initialization failed; GameBubble may not be reached.\\n");
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpQueueResidenceInit(&c->QueueResidence, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] QueueResidence initialization failed; GameBubble may not be reached.\\n");
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpBufferbloatInit(&c->Bufferbloat, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Bufferbloat initialization failed; GameBubble may not be reached.\\n");
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpShaperInit(&c->Shaper, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Shaper initialization failed; GameBubble may not be reached.\\n");
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    
    /* CAKE-NP is owned and driven directly by NP Core (replaces token bucket). */
    c->CakeNp = NULL;
    if (c->Cfg.CakeNpCfg.Enabled) {
        WDNP_CAKE_CONFIG cake_cfg;
        /* WDNP_CAKE_CONFIG also carries runtime coordination atomics that
         * are not persisted in WDNP_CFG_CAKE_NP. Never pass stack garbage
         * into WdnpCakeInit. */
        WdnpZero(&cake_cfg, sizeof(cake_cfg));
        cake_cfg.MaxFlows         = c->Cfg.CakeNpCfg.MaxFlows;
        cake_cfg.MaxHosts         = c->Cfg.CakeNpCfg.MaxHosts;
        cake_cfg.FlowLimit        = c->Cfg.CakeNpCfg.FlowLimit;
        cake_cfg.HostLimit        = c->Cfg.CakeNpCfg.HostLimit;
        cake_cfg.FlowQuantum      = c->Cfg.CakeNpCfg.FlowQuantum;
        cake_cfg.HostQuantum      = c->Cfg.CakeNpCfg.HostQuantum;
        cake_cfg.MemLimitKb       = c->Cfg.CakeNpCfg.MemLimitKb;
        cake_cfg.DiffservMode     = c->Cfg.CakeNpCfg.DiffservMode;
        cake_cfg.IsolationMode    = c->Cfg.CakeNpCfg.IsolationMode;
        cake_cfg.NatMode          = c->Cfg.CakeNpCfg.NatMode;
        cake_cfg.AckFilterMode    = c->Cfg.CakeNpCfg.AckFilterMode;
        cake_cfg.CobaltTargetMs   = c->Cfg.CakeNpCfg.CobaltTargetMs;
        cake_cfg.CobaltIntervalMs = c->Cfg.CakeNpCfg.CobaltIntervalMs;
        cake_cfg.EcnEnabled       = c->Cfg.CakeNpCfg.EcnEnabled;
        cake_cfg.BandwidthBps     = c->Cfg.CakeNpCfg.BandwidthBps;
        cake_cfg.RttMs            = c->Cfg.CakeNpCfg.RttMs;
        cake_cfg.AutorateIngress  = c->Cfg.CakeNpCfg.AutorateIngress;
        cake_cfg.OverheadBytes    = c->Cfg.CakeNpCfg.OverheadBytes;
        cake_cfg.PtmMode          = c->Cfg.CakeNpCfg.PtmMode;
        cake_cfg.EnableMpu        = c->Cfg.CakeNpCfg.EnableMpu;
        cake_cfg.MpuBytes         = c->Cfg.CakeNpCfg.MpuBytes;
        cake_cfg.SplitGso         = c->Cfg.CakeNpCfg.SplitGso;
        cake_cfg.AckBudgetPerSec  = c->Cfg.CakeNpCfg.AckBudgetPerSec;
        cake_cfg.WashDscp         = c->Cfg.CakeNpCfg.WashDscp;
        cake_cfg.FwmarkMask       = c->Cfg.CakeNpCfg.FwmarkMask;
        cake_cfg.AutoCalibrate    = c->Cfg.CakeNpCfg.AutoCalibrate;
        cake_cfg.Enabled          = TRUE;

        if (WdnpCakeInit(&c->CakeNp, &cake_cfg)) {
            /* Core owns CAKE directly; do not route packet ownership through Shaper. */
            WdxControlLogAt(CC_LOG_INFO, "CAKE-NP initialized under NP Core\n");
        } else {
            WdxControlLogAt(CC_LOG_ERROR, "CAKE-NP init FAILED\n");
            c->CakeNp = NULL;
        }
    }

if (!WdnpTcpInferInit(&c->TcpInfer, &c->Cfg)) {
    WdxControlLogAt(CC_LOG_ERROR,
        "[NP CORE] TcpInfer initialization failed; GameBubble may not be reached.\\n");
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpAckCompressInit(&c->AckCompress, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] AckCompress initialization failed; GameBubble may not be reached.\\n");
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpPlpmtudInit(&c->Plpmtud, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Plpmtud initialization failed; GameBubble may not be reached.\\n");
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpCongestionFusionInit(&c->Fusion, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] CongestionFusion initialization failed; GameBubble may not be reached.\\n");
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpDeadlineInit(&c->Deadline, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Deadline initialization failed; GameBubble may not be reached.\\n");
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpFairnessInit(&c->Fairness, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Fairness initialization failed; GameBubble may not be reached.\\n");
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpFingerprintInit(&c->Fingerprint, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Fingerprint initialization failed; GameBubble may not be reached.\\n");
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpCadenceInit(&c->Cadence, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Cadence initialization failed; GameBubble may not be reached.\\n");
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpLossClassifierInit(&c->LossClassifier, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] LossClassifier initialization failed; GameBubble may not be reached.\\n");
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpPathAnomalyInit(&c->PathAnomaly, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] PathAnomaly initialization failed; GameBubble may not be reached.\\n");
        WdnpLossClassifierDestroy(&c->LossClassifier);
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpFeatureScorerInit(&c->FeatureScorer, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] FeatureScorer initialization failed; GameBubble may not be reached.\\n");
        WdnpPathAnomalyDestroy(&c->PathAnomaly);
        WdnpLossClassifierDestroy(&c->LossClassifier);
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpRollbackInit(&c->Rollback, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Rollback initialization failed; GameBubble may not be reached.\\n");
        WdnpFeatureScorerDestroy(&c->FeatureScorer);
        WdnpPathAnomalyDestroy(&c->PathAnomaly);
        WdnpLossClassifierDestroy(&c->LossClassifier);
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpProfileInit(&c->Profile, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Profile initialization failed; GameBubble may not be reached.\\n");
        WdnpRollbackDestroy(&c->Rollback);
        WdnpFeatureScorerDestroy(&c->FeatureScorer);
        WdnpPathAnomalyDestroy(&c->PathAnomaly);
        WdnpLossClassifierDestroy(&c->LossClassifier);
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }
    if (!WdnpFeatureMatrixInit(&c->FeatureMatrix, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] FeatureMatrix initialization failed; GameBubble may not be reached.\\n");
        WdnpProfileDestroy(&c->Profile);
        WdnpRollbackDestroy(&c->Rollback);
        WdnpFeatureScorerDestroy(&c->FeatureScorer);
        WdnpPathAnomalyDestroy(&c->PathAnomaly);
        WdnpLossClassifierDestroy(&c->LossClassifier);
        WdnpCadenceDestroy(&c->Cadence);
        WdnpFingerprintDestroy(&c->Fingerprint);
        WdnpFairnessDestroy(&c->Fairness);
        WdnpDeadlineDestroy(&c->Deadline);
        WdnpCongestionFusionDestroy(&c->Fusion);
        WdnpPlpmtudDestroy(&c->Plpmtud);
        WdnpAckCompressDestroy(&c->AckCompress);
        WdnpTcpInferDestroy(&c->TcpInfer);
        if (c->CakeNp) { WdnpCakeDestroy(c->CakeNp); c->CakeNp = NULL; }
        WdnpShaperDestroy(&c->Shaper);
        WdnpBufferbloatDestroy(&c->Bufferbloat);
        WdnpQueueResidenceDestroy(&c->QueueResidence);
        WdnpPathTraceDestroy(&c->PathTrace);
        WdnpCoalesceDestroy(&c->Coalesce);
        WdnpReliabilityDestroy(&c->Reliability);
        WdnpPoolDestroy(&c->Pool);
        WdnpQueueDestroy(&c->Queue);
        WdnpEcnDestroy(&c->Ecn);
        WdnpBbrDestroy(&c->Bbr);
        WdnpAdaptiveDestroy(&c->Adaptive);
        WdnpDedupDestroy(&c->Dedup);
        WdnpProcDestroy(&c->Proc);
        WdnpRttDestroy(&c->Rtt);
        WdnpNoDelayDestroy(&c->NoDelay);
        WdnpMtuDestroy(&c->Mtu);
        WdnpFloodGuardDestroy(&c->FloodGuard);
        WdnpAckTrackerDestroy(&c->AckTracker);
        WdnpFlowTableDestroy(&c->Flows);
        DeleteCriticalSection(&c->Lock);
        return FALSE;
    }

    if (!WdnpCrossLayerInit(&c->CrossLayer, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] CrossLayer initialization failed; GameBubble may not be reached.\\n");
        WdnpFeatureMatrixDestroy(&c->FeatureMatrix);
        /* ... cascade destroy ... */
        return FALSE;
    }

    if (!WdnpRsFecMgrInit(&c->RsFec, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] RsFecMgr initialization failed; GameBubble may not be reached.\\n");
        WdnpCrossLayerDestroy(&c->CrossLayer);
        WdnpFeatureMatrixDestroy(&c->FeatureMatrix);
        /* cascade... */
        return FALSE;
    }
    if (!WdnpCircuitBreakerInit(&c->CircuitBreaker, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] CircuitBreaker initialization failed; GameBubble may not be reached.\\n");
        WdnpRsFecMgrDestroy(&c->RsFec);
        WdnpCrossLayerDestroy(&c->CrossLayer);
        /* cascade... */
        return FALSE;
    }
    if (!WdnpAblationInit(&c->Ablation, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Ablation initialization failed; GameBubble may not be reached.\\n");
        WdnpCircuitBreakerDestroy(&c->CircuitBreaker);
        WdnpRsFecMgrDestroy(&c->RsFec);
        WdnpCrossLayerDestroy(&c->CrossLayer);
        /* cascade... */
        return FALSE;
    }

    /* ★★ Phase 4 modules */
    if (!WdnpDpcInit(&c->Dpc, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Dpc initialization failed; GameBubble may not be reached.\\n");
        WdnpAblationDestroy(&c->Ablation);
        /* cascade ... */
        return FALSE;
    }
    if (!WdnpPtiInit(&c->Pti, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] Pti initialization failed; GameBubble may not be reached.\\n");
        WdnpDpcDestroy(&c->Dpc);
        WdnpAblationDestroy(&c->Ablation);
        /* cascade ... */
        return FALSE;
    }
    if (!WdnpCpuSteerInit(&c->CpuSteer, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] CpuSteer initialization failed; GameBubble may not be reached.\\n");
        WdnpPtiDestroy(&c->Pti);
        WdnpDpcDestroy(&c->Dpc);
        WdnpAblationDestroy(&c->Ablation);
        /* cascade ... */
        return FALSE;
    }
	
    if (!WdnpGameBubbleInit(&c->GameBubble, &c->Cfg)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP CORE] GameBubble initialization failed; GameBubble may not be reached.\\n");
        WdnpCpuSteerDestroy(&c->CpuSteer);
        /* ... cascade unwind ... */
        return FALSE;
    }
	
    if (!WdnpFreeListInit(&c->AckFreelist,
                          c->Cfg.LockfreeCfg.FreelistCapacity)) {
        WdnpCpuSteerDestroy(&c->CpuSteer);
        WdnpPtiDestroy(&c->Pti);
        WdnpDpcDestroy(&c->Dpc);
        WdnpAblationDestroy(&c->Ablation);
        /* cascade ... */
        return FALSE;
    }

    /* ★★ Ablation candidates */
    WdnpAblationRegisterCandidate(&c->Ablation, WDNP_FS_FEAT_FEC,     TRUE);
    WdnpAblationRegisterCandidate(&c->Ablation, WDNP_FS_FEAT_ECN,     TRUE);
    WdnpAblationRegisterCandidate(&c->Ablation, WDNP_FS_FEAT_SHAPER,  TRUE);
    WdnpAblationRegisterCandidate(&c->Ablation, WDNP_FS_FEAT_DEADLINE,TRUE);
    WdnpAblationRegisterCandidate(&c->Ablation, WDNP_FS_FEAT_FAIRNESS,TRUE);

    /* ---- Shaper: از config مقدار اولیه ---- */
    if (c->Cfg.ShaperCfg.CapacityManualBps > 0) {
        WdnpShaperSetCapacity(&c->Shaper, c->Cfg.ShaperCfg.CapacityManualBps);
    }
    WdnpFairnessSetCapacity(&c->Fairness,
                             c->Cfg.FairnessCfg.CapacityPps,
                             c->Cfg.FairnessCfg.CapacityBps);
    if (c->Cfg.PlpmtudCfg.TunnelOverheadBytes > 0) {
        WdnpPlpmtudSetTunnelOverhead(&c->Plpmtud,
                                      c->Cfg.PlpmtudCfg.TunnelOverheadBytes);
    }

    /* ---- Feature Scorer: register همه features ---- */
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_FEC,
                               "fec", c->Cfg.EnableFec);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_SHAPER,
                               "shaper", c->Cfg.ShaperCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_BBR,
                               "bbr", c->Cfg.Bbr.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_ECN,
                               "ecn", c->Cfg.Ecn.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_QUEUE,
                               "queue", c->Cfg.Queue.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_DEDUP,
                               "dedup", c->Cfg.Deduplication.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_DEADLINE,
                               "deadline", c->Cfg.DeadlineCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_FAIRNESS,
                               "fairness", c->Cfg.FairnessCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_PACING,
                               "pacing", c->Cfg.CakeNpCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_FINGERPRINT,
                               "fingerprint", c->Cfg.FingerprintCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_CADENCE,
                               "cadence", c->Cfg.CadenceCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_LOSS_CLASS,
                               "loss_class", c->Cfg.LossClassifierCfg.Enabled);
    WdnpFeatureScorerRegister(&c->FeatureScorer, WDNP_FS_FEAT_PATH_ANOMALY,
                               "path_anomaly", c->Cfg.PathAnomalyCfg.Enabled);

    /* ★★ Adaptive PreChange hook — Rollback واقعی */
    WdnpAdaptiveSetPreChangeHook(&c->Adaptive,
                                  npcore_adaptive_prechange,
                                  c);
    c->AdaptiveRollbackSlotId = 0;

    c->LastLoadCalcMs = WdnpNowMs();

    /* ★★ به Cake بگو که NP Shaper فعاله یا نه */
    /* ★★ REMOVED: WinDivertCakeSetNpShaperActive — CAKE in NP now */

    c->TickInterval = 256;
    c->TickCounter  = 0;

    /* Initialize the retransmit lock only after all fallible subsystem
     * initialization has succeeded; failure unwinds never leave it live. */
    InitializeCriticalSection(&c->RetxLock);
    c->Inited = TRUE;

    if (c->Cfg.EnableSystemTweaks) {
        WinDivertNpApplySystemTweaks(&c->Cfg);
    }

    return TRUE;
}

/* ============================================================ */
/* ★★ Begin stop — قبل از Destroy                                */
/* ============================================================ */

VOID WdnpCoreBeginStop(WDNP_CORE *c)
{
    if (!c) return;

    /* 1. علامت‌گذاری — هیچ پکت جدیدی پردازش نشود */
    InterlockedExchange(&c->Stopping, 1);

    /* 2. drain generated fragments and CAKE-owned packets. */
    WdnpFragQueueReset();
    if (c->CakeNp) {
        WdnpCakeReset(c->CakeNp);
    }

    WdxControlLogAt(CC_LOG_INFO, "CORE begin stop — queue drained\n");
}

/* ============================================================ */
/* ★★ Dequeue — برای CAKE pacing                                */
/* ============================================================ */

UINT32 WdnpCoreDequeue(WDNP_CORE *c,
                        WDNP_DEQUEUED_PACKET *out,
                        UINT32 max_out,
                        UINT64 now_ms)
{
    UINT32 n = 0;
    UINT32 attempts = 0;
    UINT32 max_attempts;

    if (!c || !c->Inited || !out || max_out == 0)
        return 0;

    if (InterlockedCompareExchange(&c->Stopping, 1, 1) == 1)
        return 0;

    /* ★★ Drain generated IP fragments first ★★ */
    while (n < max_out) {
        UINT8 *frag_pkt = NULL;
        UINT frag_len = 0;
        if (!WdnpFragQueuePop(&frag_pkt, &frag_len)) break;

        out[n].PktData = frag_pkt;
        out[n].PktLen = frag_len;
        out[n].PaceUs = 0;
        out[n].FlowHash = 0;
        out[n].ContextId = 0; // Context 0 = Fragment
        out[n].PaceAtNs = 0;
        out[n].Dropped = FALSE;
        n++;
    }

    if (!c->CakeNp || n >= max_out)
        return n;

    max_attempts = max_out * 4;

    while (n < max_out && attempts < max_attempts) {
        UINT8 *pkt = NULL;
        UINT32 len = 0, fh = 0, pace = 0;
        UINT64 context_id = 0, pace_at_ns = 0;
        INT rc;

        attempts++;

        /* Core dequeues directly from its owned CAKE instance. */
        rc = WdnpCakeDequeueEx(c->CakeNp, &pkt, &len, &fh, &pace,
                               &context_id, &pace_at_ns, now_ms);

        if (rc == 0 && pkt) {
            out[n].PktData  = pkt;
            out[n].PktLen   = len;
            out[n].PaceUs   = pace;
            out[n].FlowHash = fh;
            out[n].ContextId = context_id;
            out[n].PaceAtNs = pace_at_ns;
            out[n].Dropped = FALSE;
            n++;
        } else if (rc == 2 && context_id != 0) {
            /* CAKE dropped an already-owned packet in COBALT. Emit a
             * metadata-only completion so Relay can release its track slot. */
            out[n].PktData = NULL;
            out[n].PktLen = 0;
            out[n].PaceUs = 0;
            out[n].FlowHash = 0;
            out[n].ContextId = context_id;
            out[n].PaceAtNs = 0;
            out[n].Dropped = TRUE;
            InterlockedIncrement64(&c->PacketsDropped);
            n++;
        } else if (rc == 1) {
            continue;
        } else {
            break;
        }
    }

    return n;
}

VOID WdnpCoreDestroy(WDNP_CORE *c)
{
    UINT32 i;

    if (!c || !c->Inited) return;

    WdnpCoreBeginStop(c);

    /* ============================================================ */
    /* ★★ Extended modules — Destroy (reverse order)                */
    /* ============================================================ */
        
    WdnpFreeListDestroy(&c->AckFreelist);
	WdnpGameBubbleDestroy(&c->GameBubble);
    WdnpCpuSteerDestroy(&c->CpuSteer);
    WdnpPtiDestroy(&c->Pti);
    WdnpDpcDestroy(&c->Dpc);
    WdnpAblationDestroy(&c->Ablation);
    WdnpCircuitBreakerDestroy(&c->CircuitBreaker);
    WdnpRsFecMgrDestroy(&c->RsFec);
    WdnpCrossLayerDestroy(&c->CrossLayer);
    WdnpFeatureMatrixDestroy(&c->FeatureMatrix);
    WdnpProfileDestroy(&c->Profile);
    WdnpRollbackDestroy(&c->Rollback);
    WdnpFeatureScorerDestroy(&c->FeatureScorer);
    WdnpPathAnomalyDestroy(&c->PathAnomaly);
    WdnpLossClassifierDestroy(&c->LossClassifier);
    WdnpCadenceDestroy(&c->Cadence);
    WdnpFingerprintDestroy(&c->Fingerprint);
    WdnpFairnessDestroy(&c->Fairness);
    WdnpDeadlineDestroy(&c->Deadline);
    WdnpCongestionFusionDestroy(&c->Fusion);
    WdnpPlpmtudDestroy(&c->Plpmtud);
    WdnpAckCompressDestroy(&c->AckCompress);
    WdnpTcpInferDestroy(&c->TcpInfer);
    /* Destroy the Core-owned CAKE instance after packet workers have drained. */
    if (c->CakeNp) {
        WdnpCakeDestroy(c->CakeNp);
        c->CakeNp = NULL;
    }
    WdnpShaperDestroy(&c->Shaper);
    WdnpBufferbloatDestroy(&c->Bufferbloat);
    WdnpQueueResidenceDestroy(&c->QueueResidence);
    WdnpPathTraceDestroy(&c->PathTrace);
    WdnpCoalesceDestroy(&c->Coalesce);
    WdnpReliabilityDestroy(&c->Reliability);
    WdnpPoolDestroy(&c->Pool);

    WdnpQueueDestroy(&c->Queue);
    WdnpEcnDestroy(&c->Ecn);
    WdnpBbrDestroy(&c->Bbr);
    WdnpAdaptiveDestroy(&c->Adaptive);
    WdnpDedupDestroy(&c->Dedup);
    WdnpProcDestroy(&c->Proc);
    WdnpRttDestroy(&c->Rtt);

    WdnpNoDelayDestroy(&c->NoDelay);
    WdnpMtuDestroy(&c->Mtu);
    WdnpFloodGuardDestroy(&c->FloodGuard);
    WdnpAckTrackerDestroy(&c->AckTracker);
    WdnpFlowTableDestroy(&c->Flows);

    for (i = 0; i < c->PendingAckCount; i++) {
        if (c->PendingAcks[i].Payload)
            HeapFree(GetProcessHeap(), 0, c->PendingAcks[i].Payload);
    }
    c->PendingAckCount = 0;

    /* FIX: free any pending retransmit payloads and destroy the lock. */
    for (i = 0; i < c->PendingRetransmitCount; i++) {
        if (c->PendingRetransmits[i].Payload)
            HeapFree(GetProcessHeap(), 0, c->PendingRetransmits[i].Payload);
    }
    c->PendingRetransmitCount = 0;
    DeleteCriticalSection(&c->RetxLock);

    DeleteCriticalSection(&c->Lock);
    c->Inited = FALSE;
}

static BOOL npcore_cake_cfg_equal(
    const WDNP_CFG_CAKE_NP *a, const WDNP_CFG_CAKE_NP *b)
{
    if (!a || !b) return FALSE;
    return a->Enabled == b->Enabled &&
           a->MaxFlows == b->MaxFlows &&
           a->MaxHosts == b->MaxHosts &&
           a->FlowLimit == b->FlowLimit &&
           a->HostLimit == b->HostLimit &&
           a->FlowQuantum == b->FlowQuantum &&
           a->HostQuantum == b->HostQuantum &&
           a->MemLimitKb == b->MemLimitKb &&
           a->DiffservMode == b->DiffservMode &&
           a->IsolationMode == b->IsolationMode &&
           a->NatMode == b->NatMode &&
           a->AckFilterMode == b->AckFilterMode &&
           a->CobaltTargetMs == b->CobaltTargetMs &&
           a->CobaltIntervalMs == b->CobaltIntervalMs &&
           a->EcnEnabled == b->EcnEnabled &&
           a->BandwidthBps == b->BandwidthBps &&
           a->RttMs == b->RttMs &&
           a->AutorateIngress == b->AutorateIngress &&
           a->OverheadBytes == b->OverheadBytes &&
           a->PtmMode == b->PtmMode &&
           a->EnableMpu == b->EnableMpu &&
           a->MpuBytes == b->MpuBytes &&
           a->SplitGso == b->SplitGso &&
           a->AckBudgetPerSec == b->AckBudgetPerSec &&
           a->WashDscp == b->WashDscp &&
           a->FwmarkMask == b->FwmarkMask &&
           a->AutoCalibrate == b->AutoCalibrate;
}

BOOL WdnpCoreReloadConfig(WDNP_CORE *c)
{
    WDNP_CONFIG nc;

    if (!c) return FALSE;
    if (!WinDivertNpConfigLoad(&nc, NULL)) return FALSE;
    npcore_sanitize_unsupported_features(&nc);

    EnterCriticalSection(&c->Lock);

    /* CAKE owns queued packet buffers and Relay cookies. Its live topology,
     * limits and AQM mode cannot be replaced by a shallow config copy.
     * Until a drain/rebuild barrier exists, reject CAKE changes explicitly
     * instead of reporting a successful reload while keeping stale settings. */
    if ((c->CakeNp != NULL) != (c->Cfg.CakeNpCfg.Enabled != FALSE)) {
        LeaveCriticalSection(&c->Lock);
        WdxControlLogAt(CC_LOG_ERROR,
            "CAKE-NP instance/config mismatch; live reload rejected.\n");
        return FALSE;
    }
    if (!npcore_cake_cfg_equal(&c->Cfg.CakeNpCfg, &nc.CakeNpCfg)) {
        LeaveCriticalSection(&c->Lock);
        WdxControlLogAt(CC_LOG_ERROR,
            "CAKE-NP config changed; live reload rejected. Restart NP after "
            "the CAKE queue is drained to apply these settings.\n");
        return FALSE;
    }

    c->Cfg.EnableFastPath          = nc.EnableFastPath;
    c->Cfg.EnableQosMarking        = nc.EnableQosMarking;
    c->Cfg.EnableQosMarkingGaming  = nc.EnableQosMarkingGaming;
    c->Cfg.EnablePacing            = nc.EnablePacing;
    c->Cfg.EnableFec               = nc.EnableFec;
    c->Cfg.EnableReliability       = nc.EnableReliability;
    c->Cfg.EnableCoalescingControl = nc.EnableCoalescingControl;
    c->Cfg.EnableFloodGuard        = nc.EnableFloodGuard;
    c->Cfg.EnableMtuManager        = nc.EnableMtuManager;
    c->Cfg.EnableNoDelay           = nc.EnableNoDelay;
    c->Cfg.EnableSystemTweaks      = nc.EnableSystemTweaks;
    c->Cfg.EnableProcessOptimizer  = nc.EnableProcessOptimizer;
    c->Cfg.ConfigReloadIntervalMs  = nc.ConfigReloadIntervalMs;
    c->Cfg.LogLevel                = nc.LogLevel;

    c->Cfg.Adaptive.AdaptiveMode    = nc.Adaptive.AdaptiveMode;
    c->Cfg.Adaptive.AdaptiveTickMs  = nc.Adaptive.AdaptiveTickMs;
    c->Cfg.RttTracker.Enabled       = nc.RttTracker.Enabled;
    c->Cfg.Deduplication.Enabled    = nc.Deduplication.Enabled;
    c->Cfg.Process.Enabled          = nc.Process.Enabled;
    c->Cfg.Process.RefreshIntervalMs= nc.Process.RefreshIntervalMs;
    /* CoreOnly contains only value fields and fixed-size maps. Reload runs
     * after packet calls are quiesced by WinDivertNpReloadConfig. */
    c->Cfg.CoreOnly = nc.CoreOnly;
    c->Cfg.GameBubble = nc.GameBubble;
    if (c->GameBubble.TxAdaptiveWindowUs < nc.GameBubble.OutboundAdaptiveWindowMinUs)
        c->GameBubble.TxAdaptiveWindowUs = nc.GameBubble.OutboundAdaptiveWindowMinUs;
    if (c->GameBubble.TxAdaptiveWindowUs > nc.GameBubble.OutboundAdaptiveWindowMaxUs)
        c->GameBubble.TxAdaptiveWindowUs = nc.GameBubble.OutboundAdaptiveWindowMaxUs;
    if (c->GameBubble.RxAdaptiveWindowUs < nc.GameBubble.InboundAdaptiveWindowMinUs)
        c->GameBubble.RxAdaptiveWindowUs = nc.GameBubble.InboundAdaptiveWindowMinUs;
    if (c->GameBubble.RxAdaptiveWindowUs > nc.GameBubble.InboundAdaptiveWindowMaxUs)
        c->GameBubble.RxAdaptiveWindowUs = nc.GameBubble.InboundAdaptiveWindowMaxUs;
    c->GameBubble.AdaptiveWindowUs =
        (c->GameBubble.TxAdaptiveWindowUs > c->GameBubble.RxAdaptiveWindowUs) ?
        c->GameBubble.TxAdaptiveWindowUs : c->GameBubble.RxAdaptiveWindowUs;

    LeaveCriticalSection(&c->Lock);
    return TRUE;
}

/* ============================================================ */
/* L2 -> L3                                                      */
/* ============================================================ */

WDNP_PACKET_ACTION WdnpCoreProcessL2(WDNP_CORE *c, UINT8 *raw, UINT len)
{
    UINT16 ethertype;
    UINT off = 14;
    UINT8 version;

    if (!c || !c->Inited || !raw || len < 1)
        return WDNP_ACTION_FORWARD;

    {
        UINT8 v = (raw[0] >> 4) & 0x0F;
        if (v == 4 || v == 6) {
            return WdnpCoreProcessL3(c, raw, len);
        }
    }

    if (len < 14) return WDNP_ACTION_FORWARD;

    ethertype = WdnpBe16(raw + 12);

    {
        UINT vlan_count = 0;
        while ((ethertype == 0x8100u || ethertype == 0x88A8u) &&
               vlan_count < 4 &&
               off + 4u <= len) {
            ethertype = WdnpBe16(raw + off + 2);
            off += 4;
            vlan_count++;
        }
    }

    if (ethertype != 0x0800u && ethertype != 0x86DDu)
        return WDNP_ACTION_FORWARD;

    if (off >= len) return WDNP_ACTION_FORWARD;
    if (len - off < 20) return WDNP_ACTION_FORWARD;

    version = raw[off] >> 4;
    if (version != 4 && version != 6)
        return WDNP_ACTION_FORWARD;

    return WdnpCoreProcessL3(c, raw + off, len - off);
}

/* ============================================================ */
/* L3 process                                                    */
/* ============================================================ */

static WDNP_PACKET_ACTION wdnp_core_process_l3_internal(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, UINT64 capture_time_us)
{
    UINT ihl = 0, l4_off = 0;
    UINT8 proto = 0;
    UINT32 s_ip = 0, d_ip = 0;
    UINT8 s6[16] = {0}, d6[16] = {0};
    UINT16 sp = 0, dp = 0;
    WDNP_FLOW_KEY key;
    WDNP_FLOW_KEY game_key;
    WDNP_FLOW *flow = NULL;
    UINT64 now_ms = 0;
    BOOL ipv4;
    BOOL dpc_critical = FALSE;
    BOOL udp_exceeds_mtu = FALSE;
    UINT64 __pt_start_us = 0;
    BOOL   pkt_modified = FALSE;
    WDNP_TCPI_DIR dir = WDNP_TCPI_DIR_C2S;
       

           
    if (!c || !c->Inited || !raw || len < 20)
        return WDNP_ACTION_FORWARD;
    /* ★★ stopping check — pass-through در حال shutdown */
    if (InterlockedCompareExchange(&c->Stopping, 1, 1) == 1) {
        return WDNP_ACTION_FORWARD;
    }
    ipv4 = ((raw[0] >> 4) == 4);

    now_ms = WdnpNowMs();

    InterlockedIncrement64(&c->PacketsProcessed);

    /* ★★ Circuit Breaker counter */
    WdnpCircuitBreakerOnPacket(&c->CircuitBreaker);

    /* Under critical DPC latency, skip optional per-packet analyzers.
     * Do not count a forwarded packet as paced and do not rewrite Relay
     * worker affinity; the packet still follows the normal safety/QoS path. */
    if (c->Cfg.DpcCfg.Enabled)
        dpc_critical = WdnpDpcIsCritical(&c->Dpc);

    /* ★★ Internal Path Tracing — شروع */
    BOOL  __ptrace_on = FALSE;
    if (c->Cfg.PathTrace.Enabled) {
        __ptrace_on = WdnpPtiBeginPacket(&c->Pti);
    }

    /* Full maintenance runs on the explicit NP tick worker, not here. */

    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_FRAG);

    /* ---- ★★ Fragment check ---- */
    if (c->Cfg.Fragment.Enabled) {
        WDNP_FRAG_INFO frag_info;
        WDNP_FRAG_RESULT fres = WdnpFragParse(raw, len, c->Cfg.Fragment.MaxIpv6ExtHeaders, &frag_info);
        if (fres == WDNP_FRAG_ERR_MALFORMED) {
            /* Fail open: the fragment parser is diagnostic, not a packet
             * validity authority. Preserve the original bytes for the OS. */
            if (__ptrace_on) {
                WdnpPtiEndStep(&c->Pti);
                WdnpPtiEndPacket(&c->Pti);
            }
            return WDNP_ACTION_FORWARD;
        }
        if (fres == WDNP_FRAG_OK && frag_info.IsFragment) {
            if (!frag_info.IsSafeForFlowProcessing) {
                /* A non-first fragment has no transport ports. Fail open so
                 * a fragmented game datagram cannot be discarded before
                 * the game-flow classifier gets a chance to see its first fragment. */
                if (__ptrace_on) {
                    WdnpPtiEndStep(&c->Pti);
                    WdnpPtiEndPacket(&c->Pti);
                }
                return WDNP_ACTION_FORWARD;
            }
            /* first fragment — می‌تونه flow بسازه ولی L4 ناقصه */
        }
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_FLOOD);

    /* ---- ★★ Path trace — Mark RX ---- */
    if (c->Cfg.PathTrace.Enabled && !dpc_critical) {
        __pt_start_us = WdnpPathTraceMarkRx(&c->PathTrace);
    }

    

    if (ipv4 && c->Cfg.EnableFloodGuard) {
        if (!WdnpCoreParseIpv4(raw, len, &ihl, &l4_off, &proto,
                                &s_ip, &d_ip, &sp, &dp))
            return WDNP_ACTION_FORWARD;

        /* Game-class datagrams are fail-open: do not let the
         * generic flood guard discard a valid game packet before its flow
         * has been classified. Other traffic keeps the existing guard. */
        if (!WdnpFlowIsGamePort(&c->Cfg, sp) && !WdnpFlowIsGamePort(&c->Cfg, dp)) {
            const char *reason = NULL;
            if (!WdnpFloodGuardCheck(&c->FloodGuard, s_ip, (SIZE_T)len,
                                      now_ms, &reason)) {
                InterlockedIncrement64(&c->PacketsDropped);
                return WDNP_ACTION_DROP;
            }
        }
    } else if (ipv4) {
        if (!WdnpCoreParseIpv4(raw, len, &ihl, &l4_off, &proto,
                                &s_ip, &d_ip, &sp, &dp))
            return WDNP_ACTION_FORWARD;
    } else {
        if (!WdnpCoreParseIpv6(raw, len, &l4_off, &proto,
                                s6, d6, &sp, &dp))
            return WDNP_ACTION_FORWARD;
    }

    WdnpZero(&key, sizeof(key));
    if (ipv4) {
        key.SrcIP[0] = s_ip;
        key.DstIP[0] = d_ip;
    } else {
        UINT32 address_word;
        for (address_word = 0; address_word < 4; address_word++) {
            key.SrcIP[address_word] = WdnpBe32(s6 + address_word * 4u);
            key.DstIP[address_word] = WdnpBe32(d6 + address_word * 4u);
        }
    }
    key.SrcPort  = sp;
    key.DstPort  = dp;
    key.Protocol = proto;
    key.Family   = ipv4 ? 4 : 6;

    /* Relay capture direction is authoritative; 0xFF keeps legacy inference. */
    if (direction == 0u)
        dir = WDNP_TCPI_DIR_C2S;       /* TX: client -> server */
    else if (direction == 1u)
        dir = WDNP_TCPI_DIR_S2C;       /* RX: server -> client */
    else
        dir = npcore_detect_direction(&key);

    /*
     * GameBubble owns one bidirectional flow model. Normalize RX tuples to
     * the same client->server orientation as TX, while retaining the original
     * packet tuple for RTT-table lookups and all other NP subsystems.
     */
    game_key = key;
    if (dir == WDNP_TCPI_DIR_S2C) {
        UINT32 ip_tmp[4];
        UINT16 port_tmp;
        WdnpCopy(ip_tmp, game_key.SrcIP, sizeof(ip_tmp));
        WdnpCopy(game_key.SrcIP, game_key.DstIP, sizeof(game_key.SrcIP));
        WdnpCopy(game_key.DstIP, ip_tmp, sizeof(game_key.DstIP));
        port_tmp = game_key.SrcPort;
        game_key.SrcPort = game_key.DstPort;
        game_key.DstPort = port_tmp;
        /* Relay reverse-NAT has already rewritten the packet destination to
         * FakeIP. Restore the original client identity in the GameBubble key
         * only; keep `key`/`rtt_key` untouched for the other NP subsystems. */
        if (ipv4 && relay_fake_ip != 0 && relay_real_ip != 0 &&
            game_key.SrcIP[0] == relay_fake_ip)
            game_key.SrcIP[0] = relay_real_ip;
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_FLOW);

    flow = WdnpFlowLookupOrCreate(&c->Flows, &key);
    if (!flow) return WDNP_ACTION_FORWARD;

#define NP_FLOW_RETURN(action) do { \
    ReleaseSRWLockExclusive(&flow->PacketLock); \
    WdnpFlowRelease(&c->Flows, flow); \
    return (action); \
} while (0)

    /* The reference protects lifetime; the per-flow lock protects mutable
     * state from concurrent WinDivert MT workers handling the same tuple. */
    AcquireSRWLockExclusive(&flow->PacketLock);
    WdnpFlowTouch(flow, now_ms);

    /* Strict game-flow contract: observe cadence, then pass the original
     * packet straight through. No DSCP/TTL edits, queue ownership transfer,
     * pacing, fragmentation, reliability, deadline, dedup or policy drops. */
    if (flow->CpuClass == WDNP_CPU_CLASS_GAMING) {
        if (c->CakeNp && c->Cfg.CakeNpCfg.Enabled) {
            WdnpCakeAccountBytes(c->CakeNp,
                (dir == WDNP_TCPI_DIR_C2S) ? 0u : 1u, len, now_ms);
        }
        if (c->Cfg.EnableQosMarking && c->Cfg.EnableQosMarkingGaming &&
            ipv4 && len >= 20u) {
            /* Explicit opt-in only: set game traffic to CS5 while preserving ECN. */
            UINT8 game_tos = (UINT8)((40u << 2) | (raw[1] & 0x03u));
            if (raw[1] != game_tos) {
                raw[1] = game_tos;
                npcore_recalc_ipv4_checksum(raw, ihl);
            }
        }
        if (c->Cfg.GameBubble.Enabled &&
            !(capture_time_us && WdnpGameBubbleWasCaptureObserved(
                &c->GameBubble, &game_key,
                (dir == WDNP_TCPI_DIR_C2S) ? 0u : 1u, capture_time_us)))
            WdnpGameBubbleOnCapturePacket(&c->GameBubble, c, &game_key, &key,
                                    (dir == WDNP_TCPI_DIR_C2S) ? 0 : 1,
                                    raw, l4_off, len, capture_time_us ? capture_time_us : WdnpNowUs(),
                                    capture_time_us != 0);
        if (__ptrace_on) {
            WdnpPtiEndStep(&c->Pti);
            WdnpPtiEndPacket(&c->Pti);
        }
        NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_FINGERPRINT);

    /* ---- ★★ Fingerprint + Cadence + Loss + TCP Infer ---- */
    if (ipv4 && (proto == WDNP_IPPROTO_UDP || proto == WDNP_IPPROTO_TCP)) {
        UINT payload_off = l4_off + 8u;
        UINT payload_len;
        BOOL tcp_header_valid = FALSE;
        if (proto == WDNP_IPPROTO_TCP) {
            if (len >= l4_off + 20u) {
                UINT tcp_hdr_len = (UINT)((raw[l4_off + 12] >> 4) & 0x0Fu) * 4u;
                if (tcp_hdr_len >= 20u && tcp_hdr_len <= len - l4_off) {
                    payload_off = l4_off + tcp_hdr_len;
                    tcp_header_valid = TRUE;
                } else payload_off = len;
            } else payload_off = len;
        }
        payload_len = (len > payload_off) ? (len - payload_off) : 0;

        /* Fingerprint uses the same bidirectional client->server tuple as GameBubble.
         * The direction argument carries C2S/S2C identity; keeping the tuple
         * canonical prevents RX from creating a second, unrelated classifier flow. */
        /* Fingerprint — جهت واقعی */
        /* Fingerprint is part of game-flow discovery, not optional telemetry.
         * Keep sampling during DPC-critical periods so classification does not
         * become blind precisely when worker scheduling is under pressure. */
        if (flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
            c->Cfg.FingerprintCfg.Enabled) {
            UINT8 fp_dir = (dir == WDNP_TCPI_DIR_C2S) ? 0 : 1;
            WdnpFingerprintOnPacket(&c->Fingerprint, &game_key, len,
                                     fp_dir, now_ms);
        }

        /* Rate-based gaming upgrade.
         *
         * دو مسیر مستقل:
         *   (A) Fingerprint با اطمینان MEDIUM+ → GAMING/REALTIME
         *   (B) rate+size صریح (فقط UDP) — ۲۰/۳۰/۶۰/۶۴/۱۲۸/۱۴۴/۲۴۰ Hz
         *       را پوشش می‌دهد تا Rust (۲۰pps) و Valorant (۱۲۸pps) و
         *       CS2 (۶۴pps) حتی وقتی Fingerprint به دلیل dir_ratio یا
         *       avg_size شکست می‌خورد، شناسایی شوند.
         *
         * فقط UDP برای (B) — تا TCP 443 (Steam، مرورگر) اشتباه tag نشود.
         */
        if (flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
            c->Cfg.FingerprintCfg.Enabled) {
            BOOL upgrade = FALSE;
            WDNP_FP_TYPE fp_t = WdnpFingerprintGetType(&c->Fingerprint, &game_key);

            /* مسیر A */
            if (fp_t == WDNP_FP_TYPE_GAMING || fp_t == WDNP_FP_TYPE_REALTIME) {
                WDNP_FP_CONFIDENCE fp_conf =
                    WdnpFingerprintGetConfidence(&c->Fingerprint, &game_key);
                if (fp_conf >= WDNP_FP_CONF_MEDIUM)
                    upgrade = TRUE;
            }

            /* مسیر B — rate+size صریح، فقط UDP */
            if (!upgrade && proto == WDNP_IPPROTO_UDP) {
                UINT32 rate_pps = 0, pkt_count = 0;
                UINT16 avg_size = 0;

                if (WdnpFingerprintGetRateStats(&c->Fingerprint, &game_key,
                                                 now_ms,
                                                 &rate_pps, &avg_size,
                                                 &pkt_count)) {
                    /* پنجره‌ها با تحمل ±۲۰-۳۰٪:
                     *   15..30   → 20/30 Hz
                     *   48..80   → 60/64 Hz
                     *   80..160  → 100/128/144 Hz
                     *   180..300 → 240 Hz
                     */
                    BOOL rate_ok =
                        (rate_pps >= 15  && rate_pps <= 30)  ||
                        (rate_pps >= 48  && rate_pps <= 80)  ||
                        (rate_pps >= 80  && rate_pps <= 160) ||
                        (rate_pps >= 180 && rate_pps <= 300);

                    BOOL size_ok = (avg_size >= 40 && avg_size <= 400);

                    if (rate_ok && size_ok) {
                        upgrade = TRUE;
                        WdxControlLogAt(CC_LOG_INFO,
                            "FP rate-game upgrade: proto=%u sp=%u dp=%u "
                            "rate=%u pps size=%u samples=%u\n",
                            key.Protocol, key.SrcPort, key.DstPort,
                            (unsigned)rate_pps, (unsigned)avg_size,
                            (unsigned)pkt_count);
                    }
                }
            }

            if (upgrade) {
                flow->CpuClass = WDNP_CPU_CLASS_GAMING;
                if (c->Cfg.GameBubble.Enabled &&
                    !(capture_time_us && WdnpGameBubbleWasCaptureObserved(
                        &c->GameBubble, &game_key,
                        (dir == WDNP_TCPI_DIR_C2S) ? 0u : 1u, capture_time_us)))
                    WdnpGameBubbleOnCapturePacket(&c->GameBubble, c, &game_key, &key,
                                            (dir == WDNP_TCPI_DIR_C2S) ? 0 : 1,
                                            raw, l4_off, len, capture_time_us ? capture_time_us : WdnpNowUs(),
                                            capture_time_us != 0);
                if (__ptrace_on) {
                    WdnpPtiEndStep(&c->Pti);
                    WdnpPtiEndPacket(&c->Pti);
                }
                NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
            }
        }

        if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
        if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_CADENCE);

        /* Cadence */
        if (!dpc_critical && flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
            c->Cfg.CadenceCfg.Enabled) {
            WdnpCadenceOnPacket(&c->Cadence, &key, now_ms);
        }

        /* TCP-specific */
        if (proto == WDNP_IPPROTO_TCP && tcp_header_valid) {
            const UINT8 *tcp = raw + l4_off;
            UINT32 tcp_seq = ((UINT32)tcp[4] << 24) | ((UINT32)tcp[5] << 16) |
                             ((UINT32)tcp[6] << 8) | tcp[7];
            UINT32 tcp_ack = ((UINT32)tcp[8] << 24) | ((UINT32)tcp[9] << 16) |
                             ((UINT32)tcp[10] << 8) | tcp[11];
            UINT8  tcp_flags = tcp[13];
            UINT16 tcp_payload = (UINT16)payload_len;

            if (!dpc_critical && c->Cfg.TcpInfer.Enabled) {
                WdnpTcpInferOnPacket(&c->TcpInfer, &key,
                                      tcp_seq, tcp_ack, tcp_flags,
                                      tcp_payload, dir, now_ms);
                WdnpLossClassifierOnSeq(&c->LossClassifier, &key, tcp_seq, now_ms);
            }
            if (c->Cfg.AckCompress.Enabled && tcp_payload == 0 &&
                (tcp_flags & 0x10)) {
                WdnpAckCompressOnAck(&c->AckCompress, &key,
                                      tcp_ack, tcp_payload, now_ms);
            }
        }
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_DEADLINE);

    /* ---- ★★ Deadline ---- */
    BOOL   dl_expedite = FALSE;   /* flag برای استفاده در ادامه */
    {
        WDNP_DL_ACTION dl_action = WDNP_DL_ACTION_NORMAL;
                
        if (c->Cfg.DeadlineCfg.Enabled &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
            UINT32 importance = (len < 300) ? 80 : 40;
            WDNP_DL_CLASS dl_class = WDNP_DL_CLASS_UNKNOWN;
            {
                WDNP_FP_TYPE fp_t = WdnpFingerprintGetType(&c->Fingerprint, &game_key);
                if (flow->CpuClass == WDNP_CPU_CLASS_GAMING)
                    fp_t = WDNP_FP_TYPE_GAMING;
                switch (fp_t) {
                case WDNP_FP_TYPE_REALTIME: dl_class = WDNP_DL_CLASS_REALTIME; break;
                case WDNP_FP_TYPE_GAMING:   dl_class = WDNP_DL_CLASS_GAMING;   break;
                case WDNP_FP_TYPE_VOICE:    dl_class = WDNP_DL_CLASS_VOICE;    break;
                case WDNP_FP_TYPE_STREAM:   dl_class = WDNP_DL_CLASS_STREAM;   break;
                case WDNP_FP_TYPE_BULK:     dl_class = WDNP_DL_CLASS_BULK;     break;
                default:                    dl_class = WDNP_DL_CLASS_UNKNOWN;  break;
                }
            }
            WdnpDeadlineOnEnqueue(&c->Deadline, &key, importance, dl_class);
            dl_action = WdnpDeadlineEvaluate(&c->Deadline, &key, now_ms, NULL);

            if (dl_action == WDNP_DL_ACTION_EXPIRED) {
                WdnpDeadlineOnDequeue(&c->Deadline, &key, TRUE);
                InterlockedIncrement64(&c->PacketsDropped);
                NP_FLOW_RETURN(WDNP_ACTION_DROP);
            }
            if (dl_action == WDNP_DL_ACTION_EXPEDITE) {
                dl_expedite = TRUE;
                InterlockedIncrement64(&c->Deadline.TotalExpedited);
            }
        }
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_FAIRNESS);

    /* ---- ★★ Fairness ---- */
    if (c->Cfg.FairnessCfg.Enabled &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
        WDNP_FAIR_CLASS fc = WDNP_FAIR_CLASS_UNKNOWN;
        {
            WDNP_FP_TYPE fp_t = WdnpFingerprintGetType(&c->Fingerprint, &game_key);
            if (flow->CpuClass == WDNP_CPU_CLASS_GAMING)
                fp_t = WDNP_FP_TYPE_GAMING;
            switch (fp_t) {
            case WDNP_FP_TYPE_REALTIME: fc = WDNP_FAIR_CLASS_REALTIME; break;
            case WDNP_FP_TYPE_GAMING:   fc = WDNP_FAIR_CLASS_GAMING;   break;
            case WDNP_FP_TYPE_VOICE:    fc = WDNP_FAIR_CLASS_VOICE;    break;
            case WDNP_FP_TYPE_STREAM:   fc = WDNP_FAIR_CLASS_STREAM;   break;
            case WDNP_FP_TYPE_BULK:     fc = WDNP_FAIR_CLASS_BULK;     break;
            default:                    fc = WDNP_FAIR_CLASS_UNKNOWN;  break;
            }
        }
        WdnpFairnessOnPacket(&c->Fairness, &key, len, fc);

        {
            WDNP_FAIR_DECISION fd = WdnpFairnessEvaluate(&c->Fairness, &key, now_ms);
            if (fd == WDNP_FAIR_THROTTLE && !dl_expedite) {
                /* ★★ Shaper رو برای این flow تحت فشار بذار */
                if (c->Cfg.ShaperCfg.Enabled) {
                    WdnpShaperOnCongestion(&c->Shaper, &key, 60);
                }
            } else if (fd == WDNP_FAIR_BOOST) {
                /* BOOST — pressure رو کم کن */
                if (c->Cfg.ShaperCfg.Enabled) {
                    WdnpShaperOnCongestion(&c->Shaper, &key, 0);
                }
            } else {
                /* نرمال — pressure رو کم کن */
                if (c->Cfg.ShaperCfg.Enabled) {
                    WdnpShaperOnCongestion(&c->Shaper, &key, 0);
                }
            }
        }
    }

    /* FIX: DSCP marking فقط روی پورت‌های markable اعمال شود.
     * این دومین خط دفاع است: حتی flowهای قدیمی که قبل از این Fix
     * با DscpValue=46 ساخته شده‌اند، دیگر ترافیک غیر-Game (Steam،
     * Speedtest، وب) را EF-mark نمی‌کنند.
     * Markable = Game port یا در UdpPortDscpMap صریحاً Map شده. */
    if (ipv4 && c->Cfg.EnableQosMarking) {
        BOOL is_markable =
            WdnpFlowIsGamePort(&c->Cfg, key.SrcPort) ||
            WdnpFlowIsGamePort(&c->Cfg, key.DstPort) ||
            WinDivertNpConfigDscpForPort(&c->Cfg, key.DstPort) != 0 ||
            WinDivertNpConfigDscpForPort(&c->Cfg, key.SrcPort) != 0;

        if (is_markable) {
            UINT8 dscp = flow->DscpValue;
            if (dscp > 0 && dscp <= 63) {
                UINT8 tos = (UINT8)((dscp << 2) | (raw[1] & 0x03));
                if (raw[1] != tos) {
                    raw[1] = tos;
                    npcore_recalc_ipv4_checksum(raw, ihl);
                    pkt_modified = TRUE;
                }
            }
        }
    }

    /* ---- ★★ EXPEDITE — پکت رو از Fairness throttle معاف کن ---- */
    if (dl_expedite) {
        /* Keep gaming traffic in CS5 (CAKE's high-priority tin); use EF
         * for other explicitly expedited traffic. */
        UINT8 expedite_dscp = (flow->CpuClass == WDNP_CPU_CLASS_GAMING) ? 40 : 46;
        if (ipv4 && c->Cfg.EnableQosMarking &&
            raw[1] != (UINT8)((expedite_dscp << 2) | (raw[1] & 0x03))) {
            raw[1] = (UINT8)((expedite_dscp << 2) | (raw[1] & 0x03));
            npcore_recalc_ipv4_checksum(raw, ihl);
            pkt_modified = TRUE;
        }
        /* Shaper رو دور بزن */
        /* با set کردن یک flag، در ادامه shaper check رد می‌شه */
    }

    /* ---- ★★ Shaper — از BBR آپدیت بگیر ---- */
    if (c->Cfg.ShaperCfg.Enabled &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
        UINT64 bbr_rate = WdnpBbrGetPacingRate(&c->Bbr, &key);
        UINT64 rtprop   = WdnpBbrGetRtPropUs(&c->Bbr, &key);
        if (bbr_rate > 0) {
            WdnpShaperUpdateFromBbr(&c->Shaper, &key, bbr_rate, rtprop);
        }
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_QUEUE);

    /* ---- ★★ Queue Residence — OnEnqueue ---- */
        
    if (!dpc_critical && flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
        c->Cfg.QueueResidence.Enabled) {
        WdnpQueueResidenceOnEnqueue(&c->QueueResidence, &key);
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);

    /* ---- Process classification (once per flow) ----
     *
     * NOTE: on a gateway/relay deployment this DLL runs on the
     * second machine, NOT on the gaming machine. GetExtendedUdpTable
     * therefore only sees the gateway's own processes — it will
     * never see valorant.exe / vgc.exe / vgk.exe because those live
     * on the player's machine behind the relay. Process.Enabled
     * should be left at 0 in np_config.ini for gateway deployments;
     * the code path below is kept for completeness but is a no-op
     * when no game process is visible. */
    if (c->Cfg.Process.Enabled && flow->OwnerProcessId == 0 && ipv4 &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
        WDNP_PROC_ENTRY pe;
        if (WdnpProcGetEntry(&c->Proc, key.SrcPort, &pe)) {
            flow->OwnerProcessId = pe.Pid;
            flow->OwnerProcessKind = (UINT8)pe.Kind;
        }
    }

    /* ============================================================ */
    /* ★ FIX (Valorant, gateway-safe): anti-cheat bypass.          */
    /*                                                              */
    /* Gateway deployment note: the previous version of this bypass  */
    /* keyed off flow->OwnerProcessKind == WDNP_PROC_ANTICHEAT, but  */
    /* that field is only populated by the local process table — on  */
    /* a relay/gateway it is always UNKNOWN because the game (and    */
    /* Vanguard) run on the player's machine, not here. We now key   */
    /* the bypass off the wire-level signal that IS visible to the   */
    /* gateway: the (proto, dst_port, src_ip) tuple.                */
    /*                                                              */
    /* Vanguard heartbeat: TCP 8443 from Riot Direct AS6507 IPs.    */
    /* Riot Client auth:    TCP 5222-5223, 2099 from Riot Direct.   */
    /*                                                              */
    /* We bypass ALL policy modifications for these flows because    */
    /* any tampering (pacing, ECN, stealth, duplicate, rate-limit,   */
    /* DSCP marking) risks Vanguard detecting tampering and kicking   */
    /* or permanently banning the account.                          */
    /*                                                              */
    /* The IP whitelist reuses npfg_is_trusted_game_server() from    */
    /* flood_guard; we duplicate the inline check here to avoid      */
    /* cross-module coupling (flood_guard is optional and may be     */
    /* disabled in config).                                         */
    /* ============================================================ */
    if (ipv4) {
        BOOL is_anticheat_flow = FALSE;

        /* Vanguard anti-cheat heartbeat: TCP 8443. */
        if (proto == 6 && dp == 8443) {
            is_anticheat_flow = TRUE;
        }
        /* Riot Client auth/login: TCP 2099, 5222-5223, 8393-8400
         * from Riot Direct. These are NOT gameplay — they are the
         * Vanguard handshake and account auth. Tampering with them
         * risks anti-cheat detection even though they are not
         * heartbeats per se. */
        else if (proto == 6 &&
                 (dp == 2099 || (dp >= 5222 && dp <= 5223) ||
                  (dp >= 8393 && dp <= 8400))) {
            /* Only bypass if the peer is a Riot Direct / CloudFront
             * trusted IP. Random TCP 5223 from a non-Riot peer
             * should still get normal policy.
             *
             * npfg_is_trusted_game_server() is declared in
             * windivert_np_flood_guard.h (included via np_core.h)
             * and defined in windivert_np_flood_guard.c. */
            if (npfg_is_trusted_game_server(s_ip) ||
                npfg_is_trusted_game_server(d_ip)) {
                is_anticheat_flow = TRUE;
            }
        }

        if (is_anticheat_flow) {
            /* Count the packet so stats reflect it, but do nothing
             * else. We skip: dedup, coalescing, reliability, FEC,
             * MTU clamp, DSCP, AQM, pacing, CAKE, ECN — everything. */
            if (dir == WDNP_TCPI_DIR_C2S) {
                InterlockedIncrement64(
                    (volatile LONG64 *)&flow->PacketsSent);
                InterlockedExchangeAdd64(
                    (volatile LONG64 *)&flow->BytesSent,
                    (LONG64)len);
            } else {
                InterlockedIncrement64(
                    (volatile LONG64 *)&flow->PacketsReceived);
                InterlockedExchangeAdd64(
                    (volatile LONG64 *)&flow->BytesReceived,
                    (LONG64)len);
            }
            if (__ptrace_on) WdnpPtiEndPacket(&c->Pti);
            NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
        }
    }

    /* ============================================================ */
    /* ★★ Dedup check — فقط UDP با Reliability فعال                  */
    /*                                                              */
    /* چرا TCP رو Dedup نمی‌کنیم:                                    */
    /*   TCP خودش retransmit داره. وقتی پکت گم می‌شه، TCP با همون   */
    /*   seq دوباره می‌فرسته. اگه ما drop کنیم:                     */
    /*     1. TCP timeout می‌خوره، دوباره می‌فرسته                    */
    /*     2. بازم drop می‌شه                                        */
    /*     3. TcpInfer فکر می‌کنه loss زیاده                          */
    /*     4. CongestionFusion verdict=critical می‌ده                */
    /*     5. حلقه‌ی معیوب بی‌پایان                                    */
    /*                                                              */
    /* چرا UDP بدون Reliability خطرناکه:                             */
    /*   بازی‌ها عمداً پکت‌های یکسان می‌فرستن (keepalive, idle state,  */
    /*   خود retry). hash payload → همه‌شون drop می‌شن → قطعی.        */
    /*                                                              */
    /* فقط UDP با Reliability رو dedup کن.                          */
    /* ============================================================ */
    if (c->Cfg.Deduplication.Enabled && ipv4 &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
        BOOL   should_dedup = FALSE;
        UINT64 dedup_seq = 0;

        if (proto == WDNP_IPPROTO_UDP && flow->ReliabilityEnabled) {
            should_dedup = TRUE;
        }

        if (should_dedup) {
            if (npcore_compute_dedup_seq(raw, len, l4_off, proto,
                                           sp, dp, &dedup_seq)) {
                if (WdnpDedupCheckAndInsert(&c->Dedup, &key, dedup_seq, now_ms)) {
                    InterlockedIncrement64(&c->PacketsDropped);
                    NP_FLOW_RETURN(WDNP_ACTION_DROP);
                }
            }
        }
    }

    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_RELIABILITY);

    /* Reliability is opt-in and deliberately bypassed for game flows.
     * Incoming ACK envelopes reverse the data tuple. The Ex API releases
     * NP-owned segment buffers with the matching allocator and returns only
     * HeapAlloc-owned, metadata-complete retransmit records for Relay. */
    if (flow->ReliabilityEnabled &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING && proto == 17u) {
        UINT payload_off = l4_off + 8u;
        if (len > payload_off && (len - payload_off) >= 10u) {
            UINT64 ack_seq = 0;
            if (WdnpReliabilityParseAck(raw + payload_off,
                                        len - payload_off, &ack_seq)) {
                WDNP_FLOW_KEY ack_key = key;
                WDNP_RETX_PACKET fast_retx[8];
                UINT32 retx_cap, n_fast, ri;
                double rtt_sample_ms = 0.0;

                /* ACK direction is opposite to the data flow recorded by
                 * Reliability, RTT and AckTracker. */
                WdnpCopy(ack_key.SrcIP, key.DstIP, sizeof(ack_key.SrcIP));
                WdnpCopy(ack_key.DstIP, key.SrcIP, sizeof(ack_key.DstIP));
                ack_key.SrcPort = key.DstPort;
                ack_key.DstPort = key.SrcPort;
                WdnpZero(fast_retx, sizeof(fast_retx));

                /* Serialize producers: never advance retransmit state unless
                 * the complete metadata-bearing copy has queue capacity. */
                EnterCriticalSection(&c->RetxLock);
                retx_cap = (c->PendingRetransmitCount <
                            WDNP_CORE_MAX_PENDING_RETX) ?
                           (WDNP_CORE_MAX_PENDING_RETX -
                            c->PendingRetransmitCount) : 0u;
                if (retx_cap > 8u) retx_cap = 8u;
                n_fast = WdnpReliabilityOnAckReceivedEx(
                    &c->Reliability, &ack_key, ack_seq,
                    NULL, 0, retx_cap ? fast_retx : NULL, retx_cap,
                    &rtt_sample_ms);
                for (ri = 0; ri < n_fast; ri++) {
                    c->PendingRetransmits[c->PendingRetransmitCount++] =
                        fast_retx[ri];
                }
                LeaveCriticalSection(&c->RetxLock);

                if (n_fast > 0) {
                    InterlockedExchangeAdd64(
                        (volatile LONG64 *)&flow->Retransmits,
                        (LONG64)n_fast);
                    InterlockedExchangeAdd64(
                        (volatile LONG64 *)&flow->LossCount,
                        (LONG64)n_fast);
                }

                {
                    UINT64 ack_out_seq = 0;
                    (VOID)WdnpAckOnPacketReceived(
                        &c->AckTracker, &key, ack_seq,
                        (UINT32)(len - payload_off), FALSE, &ack_out_seq);
                }

                if (c->Cfg.RttTracker.Enabled && rtt_sample_ms > 0.0) {
                    WDNP_RTT_ENTRY rtt_entry;
                    WdnpRttOnSample(&c->Rtt, &ack_key,
                                    rtt_sample_ms, now_ms);
                    flow->RttMs = WdnpRttGet(&c->Rtt, &ack_key, &rtt_entry) &&
                                  rtt_entry.MeanRttMs > 0.0 ?
                                  rtt_entry.MeanRttMs : rtt_sample_ms;
                }

                InterlockedIncrement64(
                    (volatile LONG64 *)&flow->AcksReceived);
                InterlockedIncrement64(
                    (volatile LONG64 *)&flow->PacketsReceived);
                InterlockedExchangeAdd64(
                    (volatile LONG64 *)&flow->BytesReceived,
                    (LONG64)len);
                NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
            }
        }
    }

    /* ---- Inbound non-ACK packet (genuine ingress data) ----
     *
     * FIX: even flows that are not reliability-enabled or whose
     * leading payload bytes are not an ACK envelope still represent
     * ingress traffic that must be counted in PacketsReceived /
     * BytesReceived. The previous code only counted egress via the
     * record-outgoing block, so all ingress stats stayed at 0. */
    if (dir == WDNP_TCPI_DIR_S2C) {
        InterlockedIncrement64(
            (volatile LONG64 *)&flow->PacketsReceived);
        InterlockedExchangeAdd64(
            (volatile LONG64 *)&flow->BytesReceived,
            (LONG64)len);
    }

    /* ---- Coalescing ---- */
    /* Coalescing is intentionally inactive until Relay exposes a
     * datagram-preserving batch reinjection contract. */

    /* ---- Reliability: record outgoing ----
     *
     * FIX (was: only WdnpReliabilityOnPacketSent was wired; NP flow
     * counters and AcksSent were dead).
     *
     * This block fires only for outbound (dir == C2S) data packets.
     * (Pure inbound ACK packets returned FORWARD above; pure inbound
     * data was already counted in PacketsReceived/BytesReceived by
     * the S2C branch above.)
     *
     * We:
     *   - feed WdnpReliabilityOnPacketSent for reliability-enabled flows
     *   - tell WdnpRttOnSent (this enables the RTT tracker to compute
     *     RTT from the elapsed time between OnSent and OnSample)
     *   - count PacketsSent/BytesSent for ALL outbound packets (reliability
     *     is optional; stats should reflect every egress packet)
     *   - do not count an ACK merely because outbound data was sent;
     *     ACK counters belong at the actual send boundary.
     */
    if (dir == WDNP_TCPI_DIR_C2S) {
        if (flow->ReliabilityEnabled &&
            flow->CpuClass != WDNP_CPU_CLASS_GAMING && proto == 17u) {
            UINT payload_off = l4_off + 8u;
            if (len > payload_off) {
                UINT64 seq = ++flow->TxSeq;
                WdnpReliabilityOnPacketSent(&c->Reliability, &key, seq,
                                              raw + payload_off,
                                              len - payload_off);
            }
            /* Do not count outbound data as an ACK. The send/queue owner
             * must account for an ACK only after it is actually emitted. */
        }

        /* FIX: egress counters for all outbound packets */
        InterlockedIncrement64(
            (volatile LONG64 *)&flow->PacketsSent);
        InterlockedExchangeAdd64(
            (volatile LONG64 *)&flow->BytesSent,
            (LONG64)len);

        /* FIX: tell the RTT tracker a packet was sent, so its
         * "sample pending" state can be set. Without this, the
         * tracker never learns when the ACK that should arrive
         * was actually triggered by an outgoing packet. */
        if (c->Cfg.RttTracker.Enabled &&
            flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
            WdnpRttOnSent(&c->Rtt, &key);
        }

        /* FIX: NP Flow congestion state — mirror BBR's CwndBytes
         * and Ssthresh into the flow table. BBR maintains its own
         * per-flow state and updates it on every ACK; we propagate
         * the latest value here so the flow table is consistent
         * with what BBR has computed. Ssthresh is implicit in BBR
         * (it does not have a separate Ssthresh field — when the
         * state is PROBE_RTT, cwnd shrinks to 4 packets), so we
         * approximate: if BBR state == PROBE_RTT, set Ssthresh to
         * the current CwndBytes; otherwise leave Ssthresh untouched.
         * Cwnd is always set from WdnpBbrGetCwndBytes. */
        if (c->Cfg.Bbr.Enabled &&
            flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
            UINT32 bbr_cwnd = WdnpBbrGetCwndBytes(&c->Bbr, &key);
            if (bbr_cwnd > 0) {
                flow->Cwnd = bbr_cwnd;
                if (WdnpBbrGetState(&c->Bbr, &key) ==
                        WDNP_BBR_PROBE_RTT) {
                    flow->Ssthresh = bbr_cwnd;
                }
            }
        }
    } else {
        /* Inbound path (dir == S2C) — the S2C counter block above
         * already touched PacketsReceived/BytesReceived. We do
         * NOT touch the egress counters here; the previous code
         * unconditionally incremented PacketsSent on every packet
         * which double-counted inbound traffic. */
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_RSFEC);

    /* ★★ RS FEC encode (فقط اگه Reliability فعال و tier بالاست) */
        
    /* FEC parity is not emitted until Relay has a verified reinjection
     * path and the peer protocol is explicitly compatible. */

    /* ---- ECN marking ---- */
        
    if (ipv4 && c->Cfg.Ecn.Enabled && c->Cfg.Ecn.SetEctOnOutgoing) {
        WdnpEcnOnSent(&c->Ecn, &key, now_ms);
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);

    /* Process priority can only target a process on this same host.
     * In gateway mode OwnerProcessId is 0 (the player's PID is remote), so
     * do not boost the gateway globally or rewrite Relay worker affinity.
     * The immutable per-flow game class is used for DSCP/CAKE priority. */
    if (c->Cfg.EnableProcessOptimizer && !flow->ProcessOptimized &&
        flow->OwnerProcessId != 0) {
        WinDivertNpOptimizeProcess(&c->Cfg, flow->OwnerProcessId);
        flow->ProcessOptimized = TRUE;
    }

    /* ---- ★★ Queue Residence — OnDequeue ---- */
    if (!dpc_critical && flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
        c->Cfg.QueueResidence.Enabled) {
        WdnpQueueResidenceOnDequeue(&c->QueueResidence, &key);
    }

    if (__ptrace_on) WdnpPtiBeginStep(&c->Pti, WDNP_PTI_STEP_SHAPER);

    /* ---- ★★ CAKE-NP — تنها شِیپر ---- */
    if (c->Cfg.CakeNpCfg.Enabled && c->CakeNp && !dl_expedite &&
        context_id != 0 && WinDivertNpQueueConsumerEnabled()) {
        INT cake_rc = WdnpCakeProcessEx(c->CakeNp, &key, raw, len,
                                        context_id, now_ms);

        switch (cake_rc) {
        case WDNP_CAKE_RC_OK:
            /* CAKE owns the complete packet. Distinguish this from FAST_PATH
             * used by payload-only features so Relay can dequeue/reinject safely. */
            if (c->Cfg.DeadlineCfg.Enabled) {
                WdnpDeadlineOnDequeue(&c->Deadline, &key, FALSE);
            }
            InterlockedIncrement64(&c->PacketsPaced);
            if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
            if (__ptrace_on) WdnpPtiEndPacket(&c->Pti);
            NP_FLOW_RETURN(WDNP_ACTION_QUEUED);

        case WDNP_CAKE_RC_ACK:
            if (c->Cfg.DeadlineCfg.Enabled) {
                WdnpDeadlineOnDequeue(&c->Deadline, &key, TRUE);
            }
            InterlockedIncrement64(&c->PacketsDropped);
            if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
            if (__ptrace_on) WdnpPtiEndPacket(&c->Pti);
            NP_FLOW_RETURN(WDNP_ACTION_DROP);

        case WDNP_CAKE_RC_DROP:
        case WDNP_CAKE_RC_FULL:
            if (c->Cfg.DeadlineCfg.Enabled) {
                WdnpDeadlineOnDequeue(&c->Deadline, &key, TRUE);
            }
            InterlockedIncrement64(&c->PacketsDropped);
            WdxControlLogAt(CC_LOG_TRACE,
                "CAKE-NP drop: proto=%u sp=%u dp=%u reason=%s\n",
                key.Protocol, key.SrcPort, key.DstPort,
                cake_rc == WDNP_CAKE_RC_FULL ? "full" : "cobalt");
            if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
            if (__ptrace_on) WdnpPtiEndPacket(&c->Pti);
            NP_FLOW_RETURN(WDNP_ACTION_DROP);

        case WDNP_CAKE_RC_PASS:
        default:
            /* عبور — FORWARD عادی */
            break;
        }
    }
    /* ★★ legacy token bucket حذف شد — فقط CAKE */


    /* ---- ★★ Path Trace — Mark TX ---- */
    if (!dpc_critical && flow->CpuClass != WDNP_CPU_CLASS_GAMING &&
        c->Cfg.PathTrace.Enabled && __pt_start_us != 0) {
        WdnpPathTraceMarkTx(&c->PathTrace, __pt_start_us, &key,
                             WDNP_PT_DIR_INBOUND);
    }

    /* ---- ★★ Deadline — OnDequeue ---- */
    if (c->Cfg.DeadlineCfg.Enabled &&
        flow->CpuClass != WDNP_CPU_CLASS_GAMING) {
        WdnpDeadlineOnDequeue(&c->Deadline, &key, FALSE);
    }

    if (__ptrace_on) WdnpPtiEndStep(&c->Pti);
    if (__ptrace_on) WdnpPtiEndPacket(&c->Pti);

    /* Fragmentation transfers ownership of both fragments to the
     * dequeue/reinject queue. Keep the original packet untouched. */
    if (ipv4 && proto == WDNP_IPPROTO_UDP && udp_exceeds_mtu &&
        flow->Mtu >= 576 && WinDivertNpQueueConsumerEnabled()) {
        UINT16 max_mtu = flow->Mtu;
        if (WdnpFragSplitIpv4Udp(raw, len, max_mtu)) {
            InterlockedIncrement64(&c->PacketsPaced);
            NP_FLOW_RETURN(WDNP_ACTION_QUEUED);
        }
    }

    /* ★★ return نهایی — بر اساس pkt_modified */
    if (pkt_modified) {
        if (ipv4) npcore_recalc_ipv4_checksum(raw, ihl);
        InterlockedIncrement64(&c->BytesOptimized);
        NP_FLOW_RETURN(WDNP_ACTION_MODIFY);
    }
    NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
#undef NP_FLOW_RETURN
}

/* Explicit Relay direction: 0=TX/OUT, 1=RX/IN. */
WDNP_PACKET_ACTION WdnpCoreProcessL3Dir(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction)
{
    return WdnpCoreProcessL3DirMapped(c, raw, len, context_id, direction, 0, 0);
}

/* Relay-aware GameBubble key normalization. The address mapping is applied
 * only to the RX GameBubble key, never to the original packet/RTT/NP tuple. */
WDNP_PACKET_ACTION WdnpCoreProcessL3DirMapped(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip)
{
    if (direction > 1u)
        return WDNP_ACTION_FORWARD;
    return wdnp_core_process_l3_internal(c, raw, len, context_id, direction,
                                         relay_fake_ip, relay_real_ip, 0);
}

/* Capture-time-aware Relay variant. Zero retains the legacy processing-time
 * fallback for non-Relay callers. */
WDNP_PACKET_ACTION WdnpCoreProcessL3DirMappedAt(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, UINT64 capture_time_us)
{
    if (direction > 1u)
        return WDNP_ACTION_FORWARD;
    return wdnp_core_process_l3_internal(c, raw, len, context_id, direction,
                                         relay_fake_ip, relay_real_ip,
                                         capture_time_us);
}


/* Read-only QoS bridge. Normalize the observed packet tuple to the canonical
 * client-to-server GameBubble key, including reverse-NAT FakeIP restoration. */
BOOL WdnpCoreIsGameFlow(
    WDNP_CORE *c, UINT32 src_ip, UINT16 src_port,
    UINT32 dst_ip, UINT16 dst_port, UINT8 protocol, BOOL outbound)
{
    WDNP_FLOW_KEY game_key;
    WDNP_GAMEFLOW_TUPLE tuple;
    UINT32 fake_ip, real_ip;

    if (!c || !c->Inited || !c->Cfg.GameBubble.Enabled)
        return FALSE;
    if (WdnpGameFlowHasExplicitGamePort(
            WdnpFlowIsGamePort(&c->Cfg, src_port),
            WdnpFlowIsGamePort(&c->Cfg, dst_port)))
        return TRUE;
    if (protocol != WDNP_IPPROTO_TCP && protocol != WDNP_IPPROTO_UDP)
        return FALSE;

    fake_ip = (UINT32)InterlockedCompareExchange(&c->RelayFakeIp, 0, 0);
    real_ip = (UINT32)InterlockedCompareExchange(&c->RelayRealIp, 0, 0);
    tuple.SrcIP = src_ip;
    tuple.DstIP = dst_ip;
    tuple.SrcPort = src_port;
    tuple.DstPort = dst_port;
    tuple.Protocol = protocol;
    WdnpGameFlowNormalizeTuple(&tuple, outbound, fake_ip, real_ip);

    WdnpZero(&game_key, sizeof(game_key));
    game_key.SrcIP[0] = tuple.SrcIP;
    game_key.DstIP[0] = tuple.DstIP;
    game_key.SrcPort = tuple.SrcPort;
    game_key.DstPort = tuple.DstPort;
    game_key.Protocol = tuple.Protocol;
    game_key.Family = 4u;
    return WdnpGameBubbleIsKnownFlow(&c->GameBubble, &game_key);
}

/* Observer-only pre-QoS sample. This path parses and classifies read-only;
 * it never creates NP flow state, updates Fingerprint, or returns a packet action. */
BOOL WdnpCoreObserveGameBubbleCaptureAt(
    WDNP_CORE *c, const UINT8 *raw, UINT len, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, UINT64 capture_time_us,
    BOOL pre_nat)
{
    UINT ihl = 0, l4_off = 0;
    UINT8 proto = 0, s6[16] = {0}, d6[16] = {0};
    UINT32 s_ip = 0, d_ip = 0;
    UINT16 sp = 0, dp = 0;
    BOOL ipv4;
    BOOL known_game = FALSE;
    WDNP_FLOW_KEY key, game_key;
    WDNP_FP_TYPE fp_type;
    UINT32 rate_pps = 0, pkt_count = 0;
    UINT16 avg_size = 0;
    BOOL rate_ok;

    if (!c || !c->Inited || !raw || len < 20 || direction > 1u ||
        !capture_time_us || !c->Cfg.GameBubble.Enabled)
        return FALSE;

    InterlockedExchange(&c->RelayFakeIp, (LONG)relay_fake_ip);
    InterlockedExchange(&c->RelayRealIp, (LONG)relay_real_ip);

    ipv4 = ((raw[0] >> 4) == 4);
    if (ipv4) {
        if (!WdnpCoreParseIpv4(raw, len, &ihl, &l4_off, &proto,
                               &s_ip, &d_ip, &sp, &dp))
            return FALSE;
    } else if ((raw[0] >> 4) == 6) {
        if (!WdnpCoreParseIpv6(raw, len, &l4_off, &proto,
                               s6, d6, &sp, &dp))
            return FALSE;
    } else {
        return FALSE;
    }

    if (proto != WDNP_IPPROTO_TCP && proto != WDNP_IPPROTO_UDP)
        return FALSE;

    WdnpZero(&key, sizeof(key));
    if (ipv4) {
        key.SrcIP[0] = s_ip;
        key.DstIP[0] = d_ip;
    } else {
        UINT32 i;
        for (i = 0; i < 4; i++) {
            key.SrcIP[i] = WdnpBe32(s6 + i * 4u);
            key.DstIP[i] = WdnpBe32(d6 + i * 4u);
        }
    }
    key.SrcPort = sp;
    key.DstPort = dp;
    key.Protocol = proto;
    key.Family = ipv4 ? 4u : 6u;

    /* MT observes outbound packets before Relay NAT rewrites SrcIP to RealIP.
     * Normalize only the GameBubble observer tuple to the same post-NAT key. */
    if (pre_nat && direction == 0u && ipv4 && relay_fake_ip != 0 &&
        relay_real_ip != 0 && key.SrcIP[0] == relay_fake_ip)
        key.SrcIP[0] = relay_real_ip;

    game_key = key;
    if (direction == 1u) {
        UINT32 ip_tmp[4];
        UINT16 port_tmp;
        WdnpCopy(ip_tmp, game_key.SrcIP, sizeof(ip_tmp));
        WdnpCopy(game_key.SrcIP, game_key.DstIP, sizeof(game_key.SrcIP));
        WdnpCopy(game_key.DstIP, ip_tmp, sizeof(game_key.DstIP));
        port_tmp = game_key.SrcPort;
        game_key.SrcPort = game_key.DstPort;
        game_key.DstPort = port_tmp;
        if (ipv4 && relay_fake_ip && relay_real_ip &&
            game_key.SrcIP[0] == relay_fake_ip)
            game_key.SrcIP[0] = relay_real_ip;
    }

    known_game = WdnpFlowIsGamePort(&c->Cfg, sp) ||
                 WdnpFlowIsGamePort(&c->Cfg, dp);
    if (!known_game && c->Cfg.FingerprintCfg.Enabled) {
        fp_type = WdnpFingerprintGetType(&c->Fingerprint, &game_key);
        if (fp_type == WDNP_FP_TYPE_GAMING ||
            fp_type == WDNP_FP_TYPE_REALTIME) {
            known_game = (WdnpFingerprintGetConfidence(
                &c->Fingerprint, &game_key) >= WDNP_FP_CONF_MEDIUM);
        }

        /* Match the established read-only UDP rate/size promotion rule too.
         * This lets already-learned rate-classified flows be observed before
         * QoS without feeding or mutating Fingerprint a second time. */
        if (!known_game && proto == WDNP_IPPROTO_UDP &&
            WdnpFingerprintGetRateStats(&c->Fingerprint, &game_key,
                                        WdnpNowMs(), &rate_pps,
                                        &avg_size, &pkt_count)) {
            rate_ok =
                (rate_pps >= 15  && rate_pps <= 30)  ||
                (rate_pps >= 48  && rate_pps <= 80)  ||
                (rate_pps >= 80  && rate_pps <= 160) ||
                (rate_pps >= 180 && rate_pps <= 300);
            known_game = rate_ok && avg_size >= 40 && avg_size <= 400;
        }
    }
    if (!known_game ||
        (direction == 0u && !c->Cfg.GameBubble.EnableOutbound) ||
        (direction == 1u && !c->Cfg.GameBubble.EnableInbound))
        return FALSE;

    WdnpGameBubbleOnCapturePacket(&c->GameBubble, c, &game_key, &key,
                                  direction, raw, l4_off, len, capture_time_us, TRUE);
    return TRUE;
}

/* Compatibility API: preserve the historical private/public IP heuristic. */
WDNP_PACKET_ACTION WdnpCoreProcessL3Ex(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id)
{
    return wdnp_core_process_l3_internal(c, raw, len, context_id,
                                         0xFFu, 0, 0, 0);
}

/* Legacy API: without a caller context, packets must not enter Relay-owned CAKE queue. */
WDNP_PACKET_ACTION WdnpCoreProcessL3(WDNP_CORE *c, UINT8 *raw, UINT len)
{
    return WdnpCoreProcessL3Ex(c, raw, len, 0);
}



/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpCoreTick(WDNP_CORE *c)
{
    UINT64 now_ms;
    BOOL run_maintenance;
    UINT32 expired_acks;
    WDNP_ACK_ENTRY expired[64];

    if (!c || !c->Inited) return;

    /* Relay's periodic worker owns maintenance. Skip overlapping calls
     * rather than race flow cleanup, FEC state, adaptive policy, or queues. */
    if (InterlockedCompareExchange(&c->TickRunning, 1, 0) != 0)
        return;

    now_ms = WdnpNowMs();

    /* Keep control ticks responsive; amortize full stale-table scans so
     * maintenance cannot compete with packet bursts every millisecond. */
    run_maintenance = (c->LastMaintenanceMs == 0 ||
                       now_ms - c->LastMaintenanceMs >= 250u);
    if (run_maintenance)
        c->LastMaintenanceMs = now_ms;

    WdnpFlowCleanupExpired(&c->Flows, now_ms);

    expired_acks = WdnpAckGetExpired(&c->AckTracker, expired, 64);
    {
        UINT32 i;
        /* npcore_queue_ack owns the PendingAcks lock for each insertion. */
        for (i = 0; i < expired_acks; i++) {
            npcore_queue_ack(c, &expired[i].FlowKey, expired[i].Seq);
        }
    }

    if (run_maintenance && c->Cfg.EnableFloodGuard) {
        WdnpFloodGuardUnblockExpired(&c->FloodGuard, now_ms);
        WdnpFloodGuardCleanupStale(&c->FloodGuard, now_ms, 300000ULL);
    }
    if (run_maintenance && c->Cfg.EnableMtuManager) {
        WdnpMtuCleanupStale(&c->Mtu, now_ms, 300000ULL);
    }
    if (run_maintenance)
        WdnpNoDelayCleanupStale(&c->NoDelay, now_ms, 600000ULL);

    /* No coalescing flush without a Relay batch-send owner. */

    if (run_maintenance)
        WdnpFlowTableCleanupHosts(&c->Flows, now_ms, 300000ULL);

    /* ---- NEW subsystems ---- */
    npcore_feed_adaptive(c, now_ms);

    if (c->Cfg.Adaptive.AdaptiveMode != 1) {
        WdnpAdaptiveTick(&c->Adaptive, now_ms);
    }

    if (c->Cfg.Process.Enabled) {
        WdnpProcRefresh(&c->Proc, now_ms);
    }

    if (run_maintenance && c->Cfg.RttTracker.Enabled) {
        UINT64 idle = c->Cfg.RttTracker.CleanupIdleMs ?
                      c->Cfg.RttTracker.CleanupIdleMs : 300000ULL;
        WdnpRttCleanupStale(&c->Rtt, now_ms, idle);
    }

    if (run_maintenance && c->Cfg.Deduplication.Enabled) {
        WdnpDedupCleanupStale(&c->Dedup, now_ms);
    }

    if (c->Cfg.FusionCfg.Enabled) {
        double rtt = 0, jit = 0, loss = 0;
        UINT32 qd = 0, pt = 0;
        WdnpRttGetAggregate(&c->Rtt, &rtt, &jit, &loss);
        WdnpCrossLayerRecord(&c->CrossLayer,
                              (UINT32)(rtt * 1000.0),
                              (UINT32)(jit * 1000.0),
                              (UINT32)(loss * 10000.0),
                              qd, pt,
                              (UINT32)WdnpCongestionFusionGetScore(&c->Fusion),
                              0,
                              now_ms);
        WdnpCrossLayerTick(&c->CrossLayer, now_ms);
    }

    /* ★★ Circuit Breaker */
    {
        UINT32 cpu_load = 0;   /* TODO: real CPU load */
        WdnpCircuitBreakerTick(&c->CircuitBreaker, now_ms, cpu_load);
    }

    /* ★★ Adaptive Queue Depth */
    if (c->Cfg.Queue.Enabled && c->Cfg.FusionCfg.Enabled) {
        double rtt = 0, jit = 0, loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &rtt, &jit, &loss);
        WdnpQueueUpdateAdaptiveDepth(&c->Queue,
                                      (UINT8)WdnpCongestionFusionGetScore(&c->Fusion),
                                      (UINT32)(rtt * 1000.0),
                                      (UINT32)(loss * 10000.0),
                                      now_ms);
    }

    /* ★★ Ablation */
    if (c->Cfg.FeatureScorerCfg.Enabled) {
        WDNP_FS_FEATURE_ID disable_id = (WDNP_FS_FEATURE_ID)0xFF;
        WDNP_FS_FEATURE_ID enable_id  = (WDNP_FS_FEATURE_ID)0xFF;
        double score = WdnpCongestionFusionGetScore(&c->Fusion);

        if (WdnpAblationTick(&c->Ablation, score, now_ms,
                              &disable_id, &enable_id)) {
            if (disable_id != (WDNP_FS_FEATURE_ID)0xFF) {
                switch (disable_id) {
                case WDNP_FS_FEAT_FEC:     c->Cfg.EnableFec = FALSE; break;
                case WDNP_FS_FEAT_ECN:     c->Cfg.Ecn.Enabled = FALSE; break;
                case WDNP_FS_FEAT_SHAPER:  c->Shaper.Enabled = FALSE; break;
                case WDNP_FS_FEAT_DEADLINE:c->Cfg.DeadlineCfg.Enabled = FALSE; break;
                case WDNP_FS_FEAT_FAIRNESS:c->Cfg.FairnessCfg.Enabled = FALSE; break;
                default: break;
                }
            }
        }
        if (enable_id != (WDNP_FS_FEATURE_ID)0xFF) {
            switch (enable_id) {
            case WDNP_FS_FEAT_FEC:     /* unsupported without Relay parity send */ break;
            case WDNP_FS_FEAT_ECN:     c->Cfg.Ecn.Enabled = TRUE; break;
            case WDNP_FS_FEAT_SHAPER:  c->Shaper.Enabled = TRUE; break;
            case WDNP_FS_FEAT_DEADLINE:c->Cfg.DeadlineCfg.Enabled = TRUE; break;
            case WDNP_FS_FEAT_FAIRNESS:c->Cfg.FairnessCfg.Enabled = TRUE; break;
            default: break;
            }
        }
    }

    /* ★★ RS FEC tick */
    if (c->Cfg.EnableReliability) {
        WdnpRsFecTick(&c->RsFec, now_ms);
        if (run_maintenance)
            WdnpRsFecMgrCleanupStale(&c->RsFec, now_ms, 300000ULL);
    }

    /* ============================================================ */
    /* ★★ Extended modules — Tick                                   */
    /* ============================================================ */

    /* ---- load calculation ---- */
    {
        UINT64 elapsed_ms = now_ms - c->LastLoadCalcMs;
        if (elapsed_ms >= 1000ULL) {
            LONG64 pkts = InterlockedCompareExchange64(&c->PacketsProcessed, 0, 0);
            static LONG64 prev_pkts = 0;
            LONG64 dpkts = pkts - prev_pkts;
            prev_pkts = pkts;
            c->LastLoadPps = (UINT32)((dpkts * 1000) / elapsed_ms);
            c->LastLoadBps = 0;  /* TODO: bytes counter */
            c->LastLoadCalcMs = now_ms;
        }
    }

    /* ---- feed signals to Fusion ---- */
    if (c->Cfg.FusionCfg.Enabled) {
        /* RTT از Rtt tracker */
        double agg_rtt = 0, agg_jit = 0, agg_loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jit, &agg_loss);

        WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_RTT,
                                    agg_rtt, now_ms);
        WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_JITTER,
                                    agg_jit, now_ms);
        WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_LOSS,
                                    agg_loss * 100.0, now_ms);

        /* Bufferbloat */
        {
            UINT8 bb_sev = WdnpBufferbloatGetSeverity(&c->Bufferbloat);
            WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_BUFFERBLOAT,
                                        (double)bb_sev, now_ms);
        }

        /* TCP retx */
        {
            double tcp_retx = WdnpTcpInferGetGlobalRetransmitRate(&c->TcpInfer) * 100.0;
            WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_TCP_RETX,
                                        tcp_retx, now_ms);
        }

        /* ACK compression */
        {
            double ackc = WdnpAckCompressGetGlobalRatio(&c->AckCompress);
            WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_ACK_COMPRESS,
                                        ackc, now_ms);
        }

        /* Reorder */
        {
            double reorder = WdnpTcpInferGetGlobalReorderRate(&c->TcpInfer) * 100.0;
            WdnpCongestionFusionUpdate(&c->Fusion, WDNP_CF_SRC_REORDER,
                                        reorder, now_ms);
        }

        WdnpCongestionFusionTick(&c->Fusion, now_ms);

        /* ★★ Fusion → Adaptive */
        {
            double f_score = WdnpCongestionFusionGetScore(&c->Fusion);
            UINT32 f_verd  = (UINT32)WdnpCongestionFusionGetVerdict(&c->Fusion);
            UINT32 f_flags = WdnpCongestionFusionGetActiveFlags(&c->Fusion);
            WdnpAdaptiveSetFusionInput(&c->Adaptive, f_score, f_verd, f_flags);
        }
    }

    /* ---- Bufferbloat feed ---- */
    if (c->Cfg.Bufferbloat.Enabled) {
        double agg_rtt = 0, agg_jit = 0, agg_loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jit, &agg_loss);
        (VOID)agg_jit; (VOID)agg_loss;
        WdnpBufferbloatOnSample(&c->Bufferbloat,
                                 (UINT32)agg_rtt,
                                 c->LastLoadPps,
                                 c->LastLoadBps,
                                 now_ms);
        WdnpBufferbloatTick(&c->Bufferbloat, now_ms);
    }

    /* ---- Feed Path Anomaly ---- */
    if (c->Cfg.PathAnomalyCfg.Enabled) {
        double agg_rtt = 0, agg_jit = 0, agg_loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jit, &agg_loss);
        /* TODO: need synthetic aggregate key for PathAnomaly */
        /*
        WdnpPathAnomalyOnRtt(&c->PathAnomaly, NULL, (UINT32)agg_rtt, now_ms);
        */
        (VOID)agg_jit; (VOID)agg_loss;
        WdnpPathAnomalyTick(&c->PathAnomaly, now_ms);
    }

/* ---- Profile Selector ---- */
    if (c->Cfg.ProfileCfg.Enabled && c->Cfg.FusionCfg.Enabled) {
        UINT32 cf_verdict = (UINT32)WdnpCongestionFusionGetVerdict(&c->Fusion);
        UINT32 cf_score   = (UINT32)WdnpCongestionFusionGetScore(&c->Fusion);
        UINT32 bb_state   = (UINT32)WdnpBufferbloatGetState(&c->Bufferbloat);
        WDNP_FLOW_KEY __anom_key;
        WdnpZero(&__anom_key, sizeof(__anom_key));
        UINT32 anomaly = (UINT32)WdnpPathAnomalyGetSeverity(&c->PathAnomaly, &__anom_key);
        BOOL   gaming     = FALSE;
        {
            /* چک کن اگه gaming flow داریم */
            gaming = TRUE;  /* TODO: real check */
        }
        /* ★★ loss_type از LossClassifier */
        UINT32 loss_type = 0;
        UINT32 loss_conf = 0;
        {
            /* aggregate: از شمارنده‌های global */
            WDNP_LC_TYPE lt = WDNP_LC_TYPE_NONE;
            (VOID)lt;
            /* TODO: aggregate loss type. فعلاً 0 */
        }

        WdnpProfileEvaluate(&c->Profile,
                             cf_verdict, cf_score, bb_state,
                             loss_type, loss_conf,
                             anomaly, gaming, now_ms);
        WdnpProfileTick(&c->Profile, now_ms);
    }

    /* ---- Rollback: از Fusion metric ها استفاده کن ---- */
    if (c->Cfg.RollbackCfg.Enabled) {
        double agg_rtt = 0, agg_jit = 0, agg_loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jit, &agg_loss);
        WdnpRollbackUpdateMetrics(&c->Rollback,
                                   agg_rtt, agg_jit, agg_loss * 100.0,
                                   WdnpCongestionFusionGetScore(&c->Fusion),
                                   now_ms);
        WdnpRollbackTick(&c->Rollback, now_ms);
    }

    /* ---- Feature Scorer ---- */
    if (c->Cfg.FeatureScorerCfg.Enabled) {
        double agg_loss = 0;
        {
            double rtt = 0, jit = 0, l = 0;
            WdnpRttGetAggregate(&c->Rtt, &rtt, &jit, &l);
            (VOID)rtt; (VOID)jit;
            agg_loss = l;
        }
        /* ضبط loss rate به‌عنوان metric feature FEC */
        WdnpFeatureScorerRecord(&c->FeatureScorer, WDNP_FS_FEAT_FEC,
                                 agg_loss * 100.0, TRUE, now_ms);
        WdnpFeatureScorerTick(&c->FeatureScorer, now_ms);

        /* ★★ Auto-disable هر ۶۰ ثانیه */
        if ((now_ms - c->LastFeatureEvalMs) >= 60000ULL) {
            c->LastFeatureEvalMs = now_ms;

            WDNP_FS_FEATURE_ID candidates[8];
            UINT32 n = WdnpFeatureScorerGetDisableCandidates(
                            &c->FeatureScorer, candidates, 8);
            UINT32 i;

            for (i = 0; i < n; i++) {
                WDNP_FS_FEATURE_ID id = candidates[i];
                BOOL disabled = FALSE;

                switch (id) {
                case WDNP_FS_FEAT_FEC:
                    if (c->Cfg.EnableFec) {
                        c->Cfg.EnableFec = FALSE;
                        c->Cfg.CoreOnly.UdpEnableFec = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_SHAPER:
                    if (c->Cfg.ShaperCfg.Enabled) {
                        c->Shaper.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_ECN:
                    if (c->Cfg.Ecn.Enabled) {
                        c->Cfg.Ecn.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_QUEUE:
                    if (c->Cfg.Queue.Enabled) {
                        c->Cfg.Queue.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_DEADLINE:
                    if (c->Cfg.DeadlineCfg.Enabled) {
                        c->Cfg.DeadlineCfg.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_FAIRNESS:
                                    
                    if (c->Cfg.FairnessCfg.Enabled) {
                        c->Cfg.FairnessCfg.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                case WDNP_FS_FEAT_PATH_ANOMALY:
                    if (c->Cfg.PathAnomalyCfg.Enabled) {
                        c->Cfg.PathAnomalyCfg.Enabled = FALSE;
                        disabled = TRUE;
                    }
                    break;
                default:
                    break;
                }

                if (disabled) {
                    WdnpFeatureScorerSetEnabled(&c->FeatureScorer,
                                                 id, FALSE, now_ms);
                    WdxControlLogAt(CC_LOG_INFO,
                        "FS auto-disable: feature=%s (benefit too low)\n",
                        WdnpFeatureScorerName(id));
                }
            }
        }
    }

    /* ★★ Fairness → Shaper chain */
    if (c->Cfg.FairnessCfg.Enabled && c->Cfg.ShaperCfg.Enabled) {
        /* چک کن اگه هر flow در حال throttle هست */
        /* نرخ shaper رو کم کن اگه فشار زیاده */
        UINT32 starv = WdnpFairnessGetStarvationEvents(&c->Fairness);
        (VOID)starv;
    }

    /* ---- Feature Matrix ---- */
    if (c->Cfg.FeatureMatrixCfg.Enabled) {
        WdnpFeatureMatrixTick(&c->FeatureMatrix, now_ms);
    }

    /* ---- سایر tickها ---- */
    if (c->Cfg.PathTrace.Enabled)         WdnpPathTraceTick(&c->PathTrace, now_ms);
    if (c->Cfg.QueueResidence.Enabled)    WdnpQueueResidenceTick(&c->QueueResidence, now_ms);
    if (c->Cfg.ShaperCfg.Enabled)         WdnpShaperTick(&c->Shaper, now_ms);
    /* Core is the single CAKE coordinator: no Shaper-side CAKE tick or packet path. */
    if (c->CakeNp && c->Cfg.CakeNpCfg.Enabled) {
        LONG64 last_coord = InterlockedCompareExchange64(&c->CakeLastCoordMs, 0, 0);
        if ((last_coord == 0 ||
             now_ms - (UINT64)last_coord >= WDNP_SHAPER_COORD_TICK_MS) &&
            InterlockedCompareExchange64(&c->CakeLastCoordMs,
                                         (LONG64)now_ms, last_coord) == last_coord) {
            UINT64 bbr_bw = WdnpBbrGetPacingRate(&c->Bbr, NULL);
            UINT8 bb_sev = 0;
            LONG64 last_bw;
            LONG last_sev;

            if (c->Cfg.Bufferbloat.Enabled) {
                bb_sev = WdnpBufferbloatGetSeverity(&c->Bufferbloat);
            }
            last_bw = InterlockedCompareExchange64(&c->CakeLastBbrBtlBwBps, 0, 0);
            last_sev = InterlockedCompareExchange(&c->CakeLastBufferbloatSeverity, 0, 0);

            if (bbr_bw > 0 && bbr_bw != (UINT64)last_bw) {
                WdnpCakeSetBbrBtlBw(c->CakeNp, bbr_bw);
                InterlockedExchange64(&c->CakeLastBbrBtlBwBps, (LONG64)bbr_bw);
            }
            if ((LONG)bb_sev != last_sev) {
                WdnpCakeSetBufferbloatSeverity(c->CakeNp, bb_sev);
                InterlockedExchange(&c->CakeLastBufferbloatSeverity, (LONG)bb_sev);
            }
            /* Tick once per coordination interval, not on every packet or
             * both the 1ms timer and packet-triggered core tick paths. */
            WdnpCakeTick(c->CakeNp, now_ms);
        }
    }
    if (c->Cfg.TcpInfer.Enabled)          WdnpTcpInferTick(&c->TcpInfer, now_ms);
    if (c->Cfg.AckCompress.Enabled)       WdnpAckCompressTick(&c->AckCompress, now_ms);
    if (c->Cfg.PlpmtudCfg.Enabled)        WdnpPlpmtudTick(&c->Plpmtud, now_ms);

    /* Periodic controller work: DPC sampling, CPU-class statistics,
     * shaper state, and metadata-preserving retransmit enqueue. Relay
     * remains responsible for the actual send/reinject operation. */
    if (c->Cfg.DpcCfg.Enabled)            WdnpDpcTick(&c->Dpc, now_ms);
    if (c->Cfg.CpuSteerCfg.Enabled)       WdnpCpuSteerTick(&c->CpuSteer, now_ms);
    /* GameBubble has its own Relay 1ms tick entry point. */
    if (c->Cfg.ShaperCfg.Enabled)         WdnpShaperTick(&c->Shaper, now_ms);
    if (c->Cfg.EnableReliability) {
        WDNP_RETX_PACKET retx[8];
        UINT32 n_retx = 0, ri, available;
        WdnpZero(retx, sizeof(retx));

        /* Both ACK-triggered fast retransmits and timer-triggered RTO
         * retransmits share this queue. Hold its lock across collection and
         * insertion so no producer can consume the same free capacity. */
        EnterCriticalSection(&c->RetxLock);
        available = (c->PendingRetransmitCount <
                     WDNP_CORE_MAX_PENDING_RETX) ?
                    (WDNP_CORE_MAX_PENDING_RETX -
                     c->PendingRetransmitCount) : 0u;
        if (available > 8u) available = 8u;
        if (available) {
            n_retx = WdnpReliabilityCollectRetransmitsEx(
                &c->Reliability, now_ms, retx, available);
            for (ri = 0; ri < n_retx; ri++) {
                c->PendingRetransmits[c->PendingRetransmitCount++] = retx[ri];
            }
        }
        LeaveCriticalSection(&c->RetxLock);
    }

    if (c->Cfg.DeadlineCfg.Enabled)       WdnpDeadlineTick(&c->Deadline, now_ms);
    if (c->Cfg.FairnessCfg.Enabled)       WdnpFairnessTick(&c->Fairness, now_ms);
    if (c->Cfg.FingerprintCfg.Enabled)    WdnpFingerprintTick(&c->Fingerprint, now_ms);
    if (c->Cfg.CadenceCfg.Enabled)        WdnpCadenceTick(&c->Cadence, now_ms);
    if (c->Cfg.LossClassifierCfg.Enabled) WdnpLossClassifierTick(&c->LossClassifier, now_ms);
    if (c->Cfg.PoolCfg.Enabled)           WdnpPoolTick(&c->Pool, now_ms);

    /* Cleanup stale */
    {
        UINT64 idle = 300000ULL;
        if (run_maintenance && c->Cfg.PathTrace.Enabled)         WdnpPathTraceCleanupStale(&c->PathTrace, now_ms, idle);
        if (run_maintenance && c->Cfg.QueueResidence.Enabled)    WdnpQueueResidenceCleanupStale(&c->QueueResidence, now_ms, idle);
        if (run_maintenance && c->Cfg.ShaperCfg.Enabled)         WdnpShaperCleanupStale(&c->Shaper, now_ms, idle);
        if (run_maintenance && c->Cfg.TcpInfer.Enabled)          WdnpTcpInferCleanupStale(&c->TcpInfer, now_ms, idle);
        if (run_maintenance && c->Cfg.AckCompress.Enabled)       WdnpAckCompressCleanupStale(&c->AckCompress, now_ms, idle);
        if (run_maintenance && c->Cfg.PlpmtudCfg.Enabled)        WdnpPlpmtudCleanupStale(&c->Plpmtud, now_ms, idle);
        if (run_maintenance && c->Cfg.DeadlineCfg.Enabled)       WdnpDeadlineCleanupStale(&c->Deadline, now_ms, idle);
        if (run_maintenance && c->Cfg.FairnessCfg.Enabled)       WdnpFairnessCleanupStale(&c->Fairness, now_ms, idle);
        if (run_maintenance && c->Cfg.FingerprintCfg.Enabled)    WdnpFingerprintCleanupStale(&c->Fingerprint, now_ms, idle);
        if (run_maintenance && c->Cfg.CadenceCfg.Enabled)        WdnpCadenceCleanupStale(&c->Cadence, now_ms, idle);
        if (run_maintenance && c->Cfg.LossClassifierCfg.Enabled) WdnpLossClassifierCleanupStale(&c->LossClassifier, now_ms, idle);
    }

    WdnpBbrTick(&c->Bbr, now_ms);
    WdnpEcnTick(&c->Ecn, now_ms);

    /* ★★ Update Adaptive Input from BBR (RtProp) */
    {
        double rtt_mean = 0, jit = 0, loss = 0;
        WdnpRttGetAggregate(&c->Rtt, &rtt_mean, &jit, &loss);
        EnterCriticalSection(&c->Adaptive.Lock);
        c->Adaptive.Input.RttJitter = jit;
        c->Adaptive.Input.LossRate  = loss;
        LeaveCriticalSection(&c->Adaptive.Lock);
    }
    InterlockedExchange(&c->TickRunning, 0);
}

/* ============================================================ */
/* Pending ACKs                                                  */
/* ============================================================ */

UINT32 WdnpCorePopPendingAcks(WDNP_CORE *c,
                               WDNP_ACK_PACKET *out,
                               UINT32 max_out)
{
    UINT32 n;

    if (!c || !out || max_out == 0) return 0;

    EnterCriticalSection(&c->Lock);

    n = c->PendingAckCount;
    if (n > max_out) n = max_out;

    {
        UINT32 i;
        for (i = 0; i < n; i++) out[i] = c->PendingAcks[i];
    }

    if (n < c->PendingAckCount) {
        WdnpCopy(&c->PendingAcks[0], &c->PendingAcks[n],
                sizeof(WDNP_ACK_PACKET) * (c->PendingAckCount - n));
    }
    c->PendingAckCount -= n;

    LeaveCriticalSection(&c->Lock);
    return n;
}

VOID WdnpCoreFreeAckPacket(WDNP_ACK_PACKET *p)
{
    if (!p) return;
    if (p->Payload) {
        HeapFree(GetProcessHeap(), 0, p->Payload);
        p->Payload = NULL;
    }
    p->PayloadLen = 0;
}

/* ============================================================ */
/* Pending retransmits (UDP Reliability re-inject)               */
/* ============================================================ */

UINT32 WdnpCorePopPendingRetransmits(WDNP_CORE *c,
                                       WDNP_RETX_PACKET *out,
                                       UINT32 max_out)
{
    UINT32 n;

    if (!c || !out || max_out == 0) return 0;

    EnterCriticalSection(&c->RetxLock);

    n = c->PendingRetransmitCount;
    if (n > max_out) n = max_out;

    {
        UINT32 i;
        for (i = 0; i < n; i++) out[i] = c->PendingRetransmits[i];
    }

    if (n < c->PendingRetransmitCount) {
        WdnpCopy(&c->PendingRetransmits[0], &c->PendingRetransmits[n],
                sizeof(WDNP_RETX_PACKET) *
                    (c->PendingRetransmitCount - n));
    }
    c->PendingRetransmitCount -= n;

    LeaveCriticalSection(&c->RetxLock);
    return n;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpCoreStatsJson(WDNP_CORE *c)
{
    char *buf;
    SIZE_T cap = 8192;
    int n;
    WINDIVERT_MT_LATENCY_STATS mt_latency;
    BOOL mt_latency_ok = FALSE;
    UINT32 queue_param_set_ok_mask = 0;
    UINT32 queue_param_readback_ok_mask = 0;
    UINT64 queue_param_actual[6] = {0, 0, 0, 0, 0, 0};
    UINT8 adaptive_score = 0;
    UINT8 fec_ratio = 0;
    double agg_rtt = 0, agg_jit = 0, agg_loss = 0;
    LONG64 dup_drops = 0, reorders = 0;
    LONG64 game_tx_packets, game_rx_packets, game_tx_bytes, game_rx_bytes;
    LONG64 game_tx_samples, game_rx_samples, game_tx_sum_us, game_rx_sum_us;
    LONG64 game_tx_max_us, game_rx_max_us;
    LONG64 game_tx_iv_ewma_us, game_rx_iv_ewma_us;
    LONG64 game_tx_jit_ewma_us, game_rx_jit_ewma_us;
    double game_tx_mean_us, game_rx_mean_us;

    if (!c) return NULL;
    ZeroMemory(&mt_latency, sizeof(mt_latency));
    mt_latency_ok = WinDivertMtGetLatencyTelemetryStatsInternal(&mt_latency);

    (VOID)WinDivertRelayGetQueueParamStats(
        &queue_param_set_ok_mask, &queue_param_readback_ok_mask,
        queue_param_actual, 6);

    adaptive_score = c->Adaptive.Output.Score;
    fec_ratio      = c->Adaptive.Output.FecRatio;

    WdnpRttGetAggregate(&c->Rtt, &agg_rtt, &agg_jit, &agg_loss);

    dup_drops = InterlockedCompareExchange64(&c->Dedup.DuplicatesDropped, 0, 0);
    reorders  = InterlockedCompareExchange64(&c->Dedup.ReordersDetected, 0, 0);

    game_tx_packets = InterlockedCompareExchange64(&c->GamePacketsTx, 0, 0);
    game_rx_packets = InterlockedCompareExchange64(&c->GamePacketsRx, 0, 0);
    game_tx_bytes = InterlockedCompareExchange64(&c->GameBytesTx, 0, 0);
    game_rx_bytes = InterlockedCompareExchange64(&c->GameBytesRx, 0, 0);
    game_tx_samples = InterlockedCompareExchange64(&c->GameTxIntervalSamples, 0, 0);
    game_rx_samples = InterlockedCompareExchange64(&c->GameRxIntervalSamples, 0, 0);
    game_tx_sum_us = InterlockedCompareExchange64(&c->GameTxIntervalSumUs, 0, 0);
    game_rx_sum_us = InterlockedCompareExchange64(&c->GameRxIntervalSumUs, 0, 0);
    game_tx_max_us = InterlockedCompareExchange64(&c->GameTxIntervalMaxUs, 0, 0);
    game_rx_max_us = InterlockedCompareExchange64(&c->GameRxIntervalMaxUs, 0, 0);
    game_tx_iv_ewma_us  = InterlockedCompareExchange64(&c->GameTxIntervalEwmaUs, 0, 0);
    game_rx_iv_ewma_us  = InterlockedCompareExchange64(&c->GameRxIntervalEwmaUs, 0, 0);
    game_tx_jit_ewma_us = InterlockedCompareExchange64(&c->GameTxJitterEwmaUs, 0, 0);
    game_rx_jit_ewma_us = InterlockedCompareExchange64(&c->GameRxJitterEwmaUs, 0, 0);
    game_tx_mean_us = game_tx_samples > 0 ?
                      (double)game_tx_sum_us / (double)game_tx_samples : 0.0;
    game_rx_mean_us = game_rx_samples > 0 ?
                      (double)game_rx_sum_us / (double)game_rx_samples : 0.0;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"packets_processed\":%lld,"
        "\"packets_dropped\":%lld,"
        "\"packets_paced\":%lld,"
        "\"bytes_optimized\":%lld,"
        "\"flows_active\":%u,"
        "\"flows_peak\":%u,"
        "\"flows_free\":%u,"
        "\"mtu_tracked\":%u,"
        "\"nodelay_profiles\":%u,"
        "\"flood_blocked\":%u,"
        "\"flood_tracked\":%u,"
        "\"rtt_tracked\":%u,"
        "\"proc_tracked\":%u,"
        "\"dedup_flows\":%u,"
        "\"dedup_drops\":%lld,"
        "\"dedup_reorders\":%lld,"
        "\"adaptive_score\":%u,"
        "\"adaptive_fec\":%u,"
        "\"rtt_mean_ms\":%.2f,"
        "\"rtt_jitter_ms\":%.2f,"
        "\"loss_rate\":%.4f,"
        "\"queue_params\":{"
            "\"queue_param_ok\":%s,"
            "\"set_ok_mask\":%u,"
            "\"readback_ok_mask\":%u,"
            "\"out\":{\"queue_length\":%llu,\"queue_time_ms\":%llu,\"queue_size_bytes\":%llu},"
            "\"in\":{\"queue_length\":%llu,\"queue_time_ms\":%llu,\"queue_size_bytes\":%llu}"
        "},"
        "\"mt_latency_telemetry\":{"
            "\"enabled\":%s,"
            "\"recv_to_enqueue_us\":{\"le_50\":%llu,\"le_100\":%llu,\"le_200\":%llu,\"le_500\":%llu,\"le_1000\":%llu,\"le_2000\":%llu,\"le_5000\":%llu,\"gt_5000\":%llu},"
            "\"lane_residence_us\":{\"le_50\":%llu,\"le_100\":%llu,\"le_200\":%llu,\"le_500\":%llu,\"le_1000\":%llu,\"le_2000\":%llu,\"le_5000\":%llu,\"gt_5000\":%llu},"
            "\"lane_residence_max_us\":%llu,"
            "\"lane_dropped_full\":%llu,"
            "\"page_fault_sample_valid\":%s,"
            "\"page_fault_count\":%llu,"
            "\"page_fault_delta_1s\":%llu"
        "},"
        "\"game_timing_observer\":{"
            "\"mode\":\"observe_only\","
            "\"packets_tx\":%lld,"
            "\"packets_rx\":%lld,"
            "\"bytes_tx\":%lld,"
            "\"bytes_rx\":%lld,"
            "\"tx_interval_samples\":%lld,"
            "\"rx_interval_samples\":%lld,"
            "\"tx_mean_interval_us\":%.2f,"
            "\"rx_mean_interval_us\":%.2f,"
            "\"tx_max_interval_us\":%lld,"
            "\"rx_max_interval_us\":%lld,"
            "\"tx_interval_ewma_us\":%lld,"
            "\"rx_interval_ewma_us\":%lld,"
            "\"tx_jitter_ewma_us\":%lld,"
            "\"rx_jitter_ewma_us\":%lld"
        "},"
        "\"game_bubble\":{"
            "\"enabled\":%s,"
            "\"tx_earliest_deadline_us\":%llu,"
            "\"rx_earliest_deadline_us\":%llu,"
            "\"on_packet_deadline_publications\":{"
                "\"tx\":%lld,\"rx\":%lld},"
            "\"spin_poll\":{"
                "\"rx\":{\"episodes\":%lld,\"useful\":%lld,\"empty_polls\":%lld},"
                "\"tx\":{\"episodes\":%lld,\"useful\":%lld,\"empty_polls\":%lld}}"
        "},"
        "\"enabled\":%s"
        "}",
        (long long)InterlockedCompareExchange64(&c->PacketsProcessed,0,0),
        (long long)InterlockedCompareExchange64(&c->PacketsDropped,0,0),
        (long long)InterlockedCompareExchange64(&c->PacketsPaced,0,0),
        (long long)InterlockedCompareExchange64(&c->BytesOptimized,0,0),
        WdnpFlowCount(&c->Flows),
        c->Flows.PeakCount,
        c->Flows.FreeCount,
        WdnpMtuTrackedCount(&c->Mtu),
        WdnpNoDelayProfileCount(&c->NoDelay),
        WdnpFloodGuardBlockedCount(&c->FloodGuard),
        WdnpFloodGuardTrackedCount(&c->FloodGuard),
        c->Rtt.Count,
        c->Proc.Count,
        c->Dedup.Count,
        (long long)dup_drops,
        (long long)reorders,
        (unsigned)adaptive_score,
        (unsigned)fec_ratio,
        agg_rtt,
        agg_jit,
        agg_loss,
        (queue_param_set_ok_mask == 0x3Fu) ? "true" : "false",
        (unsigned)queue_param_set_ok_mask,
        (unsigned)queue_param_readback_ok_mask,
        (unsigned long long)queue_param_actual[0],
        (unsigned long long)queue_param_actual[1],
        (unsigned long long)queue_param_actual[2],
        (unsigned long long)queue_param_actual[3],
        (unsigned long long)queue_param_actual[4],
        (unsigned long long)queue_param_actual[5],
        (mt_latency_ok && mt_latency.Enabled) ? "true" : "false",
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[0],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[1],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[2],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[3],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[4],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[5],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[6],
        (unsigned long long)mt_latency.RecvToEnqueueBuckets[7],
        (unsigned long long)mt_latency.LaneResidenceBuckets[0],
        (unsigned long long)mt_latency.LaneResidenceBuckets[1],
        (unsigned long long)mt_latency.LaneResidenceBuckets[2],
        (unsigned long long)mt_latency.LaneResidenceBuckets[3],
        (unsigned long long)mt_latency.LaneResidenceBuckets[4],
        (unsigned long long)mt_latency.LaneResidenceBuckets[5],
        (unsigned long long)mt_latency.LaneResidenceBuckets[6],
        (unsigned long long)mt_latency.LaneResidenceBuckets[7],
        (unsigned long long)mt_latency.LaneResidenceMaxUs,
        (unsigned long long)mt_latency.TotalDroppedFull,
        (mt_latency_ok && mt_latency.PageFaultSampleValid) ? "true" : "false",
        (unsigned long long)mt_latency.PageFaultCount,
        (unsigned long long)mt_latency.PageFaultDelta,
        (long long)game_tx_packets,
        (long long)game_rx_packets,
        (long long)game_tx_bytes,
        (long long)game_rx_bytes,
        (long long)game_tx_samples,
        (long long)game_rx_samples,
        game_tx_mean_us,
        game_rx_mean_us,
        (long long)game_tx_max_us,
        (long long)game_rx_max_us,
        (long long)game_tx_iv_ewma_us,
        (long long)game_rx_iv_ewma_us,
        (long long)game_tx_jit_ewma_us,
        (long long)game_rx_jit_ewma_us,
        c->Cfg.GameBubble.Enabled ? "true" : "false",
        (unsigned long long)InterlockedCompareExchange64(
            (volatile LONG64 *)&c->GameBubble.TxEarliestNextArrivalUs, 0, 0),
        (unsigned long long)InterlockedCompareExchange64(
            (volatile LONG64 *)&c->GameBubble.RxEarliestNextArrivalUs, 0, 0),
        (long long)InterlockedCompareExchange64(&c->GameBubble.TxDeadlinePublishCount, 0, 0),
        (long long)InterlockedCompareExchange64(&c->GameBubble.RxDeadlinePublishCount, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.RxSpinFbEpisodes, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.RxSpinFbUseful, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.RxSpinFbEmptyPolls, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.TxSpinFbEpisodes, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.TxSpinFbUseful, 0, 0),
        (long long)InterlockedCompareExchange(&c->GameBubble.TxSpinFbEmptyPolls, 0, 0),
        c->Cfg.Enabled ? "true" : "false");

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

char *WdnpCoreSystemTweaksJson(WDNP_CORE *c)
{
    if (!c) return NULL;
    return WdnpNoDelaySystemTweaksJson(&c->NoDelay);
}
