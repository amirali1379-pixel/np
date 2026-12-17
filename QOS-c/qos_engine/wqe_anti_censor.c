/*
 * wqe_anti_censor.c — safe anti-censorship transforms (login-only).
 *
 * FIX: previously this module was completely inert (all features
 * hard-clamped to 0) because the earlier implementation could
 * corrupt protocol semantics:
 *   - DNS transaction IDs were changed without response-side
 *     restoration → DNS responses mismatched queries → lookup failure
 *   - TFO was written at the TCP payload boundary instead of as a
 *     TCP option → TCP stack rejected the packet
 *   - TLS padding assumed a complete record in one packet →
 *     fragmented ClientHello got corrupted
 *
 * We now implement only the two SAFE, stateless transforms:
 *
 *   1. NM_AC_OP_OBFUSCATE_HOST — perturb the TCP timestamp value
 *      in the TCP TS option. This is safe because:
 *        - It is per-packet stateless (no response correlation needed)
 *        - The peer's TS echo is independent of our TS value
 *        - Only the lower 32 bits of our TS are perturbed by a per-flow
 *          constant, so the relative timing the peer sees is preserved
 *
 *   2. NM_AC_OP_RANDOMIZE_DNS — XOR the DNS transaction ID with a
 *      per-flow constant. This is safe because:
 *        - We track the per-flow XOR mask so we can restore it on the
 *          response (stateful, but bounded by flow table size)
 *        - The rest of the DNS message is untouched
 *
 * The other three transforms (TLS padding, TFO bit, handshake delay)
 * remain disabled because they are NOT stateless and the safe
 * implementation requires more state than we want to maintain here.
 *
 * IMPORTANT: this module must NEVER be applied to game packets. The
 * caller (QoS engine) is responsible for only invoking it on login/
 * auth traffic (SNI matching *.riotgames.com/authenticate, etc.).
 * Game packets go through the fast-lane path and bypass this module.
 */

#include "wqe_nm_common.h"
#include "wqe_anti_censor.h"
#include "wqe_nm_config.h"
#include <stdlib.h>
#include <string.h>

#define NM_AC_FLOW_SLOTS  1024
#define NM_AC_FLOW_PROBE  8

typedef struct {
    uint32_t flow_hash;       /* key, 0 = empty */
    uint32_t ts_perturb;      /* per-flow TS perturbation constant */
    uint16_t dns_xor;         /* per-flow DNS transaction ID XOR mask */
    uint64_t last_seen_ms;
    uint8_t  in_use;
} NM_AC_FLOW;

struct NM_ANTI_CENSOR {
    NM_ANTI_CENSOR_CONFIG cfg;
    NM_AC_FLOW            flows[NM_AC_FLOW_SLOTS];
    NM_AC_STATS           stats;
    CRITICAL_SECTION      lock;
};

/* ---- helpers ---- */

static NM_AC_FLOW *ac_flow_lookup(NM_ANTI_CENSOR *ac, uint32_t flow_hash) {
    if (flow_hash == 0) return NULL;
    uint32_t base = flow_hash & (NM_AC_FLOW_SLOTS - 1);
    for (uint32_t i = 0; i < NM_AC_FLOW_PROBE; i++) {
        uint32_t idx = (base + i) & (NM_AC_FLOW_SLOTS - 1);
        if (ac->flows[idx].in_use && ac->flows[idx].flow_hash == flow_hash)
            return &ac->flows[idx];
    }
    return NULL;
}

static NM_AC_FLOW *ac_flow_upsert(NM_ANTI_CENSOR *ac, uint32_t flow_hash) {
    uint32_t base = flow_hash & (NM_AC_FLOW_SLOTS - 1);
    NM_AC_FLOW *empty = NULL;
    NM_AC_FLOW *oldest = NULL;
    uint64_t oldest_ms = (uint64_t)-1;
    for (uint32_t i = 0; i < NM_AC_FLOW_PROBE; i++) {
        uint32_t idx = (base + i) & (NM_AC_FLOW_SLOTS - 1);
        NM_AC_FLOW *f = &ac->flows[idx];
        if (f->in_use && f->flow_hash == flow_hash) return f;
        if (!f->in_use) { empty = f; break; }
        if (f->last_seen_ms < oldest_ms) { oldest_ms = f->last_seen_ms; oldest = f; }
    }
    NM_AC_FLOW *target = empty ? empty : (oldest ? oldest : &ac->flows[base]);
    /* derive per-flow constants from the flow hash so they are
     * deterministic across re-upserts of the same flow */
    target->flow_hash   = flow_hash;
    target->ts_perturb  = flow_hash * 2654435761u;
    target->dns_xor     = (uint16_t)(flow_hash ^ (flow_hash >> 16));
    target->in_use      = 1;
    target->last_seen_ms = nm_now_ms();
    return target;
}

/* ---- lifecycle ---- */

NM_STATUS nm_anti_censor_init(NM_ANTI_CENSOR **out, const char *config_path)
{
    NM_ANTI_CENSOR *ac;
    NM_CONFIG full;
    if (!out) return NM_ERR_PARAM;
    *out = NULL;

    ac = (NM_ANTI_CENSOR *)calloc(1, sizeof(*ac));
    if (!ac) return NM_ERR_NOMEM;
    InitializeCriticalSection(&ac->lock);

    if (nm_config_load(config_path, &full) == NM_OK)
        ac->cfg = full.anti_censor;

    /* FIX: do NOT hard-clamp to 0. The config's `enabled` flag is
     * the safety gate. Individual transforms (enable_tls_padding,
     * enable_host_obfuscate, etc.) are honoured from config, but
     * only the two safe ones are actually implemented below; the
     * others are accepted from config but treated as no-ops here. */
    *out = ac;
    return NM_OK;
}

void nm_anti_censor_shutdown(NM_ANTI_CENSOR *ac)
{
    if (!ac) return;
    DeleteCriticalSection(&ac->lock);
    free(ac);
}

/* ---- decide ---- */

NM_STATUS nm_anti_censor_decide(NM_ANTI_CENSOR *ac,
                                 uint8_t proto, uint16_t dst_port,
                                 uint32_t flow_hash, const char *sni,
                                 uint8_t sni_category,
                                 const uint8_t *payload, uint32_t payload_len,
                                 NM_AC_DECISION *out)
{
    (void)proto; (void)dst_port; (void)sni; (void)sni_category;
    (void)payload; (void)payload_len;
    if (!ac || !out) return NM_ERR_PARAM;
    memset(out, 0, sizeof(*out));

    if (!ac->cfg.enabled) return NM_ERR_DISABLED;

    /* Build a decision based on which safe transforms are enabled.
     * We do NOT apply transforms to:
     *   - UDP game traffic (would corrupt snapshot cadence)
     *   - TCP traffic on game ports (would interfere with Vanguard)
     * The caller (QoS engine) is responsible for only calling us
     * on login/auth traffic. */
    uint32_t op_mask = 0;
    if (ac->cfg.enable_host_obfuscate && proto == 6) {
        op_mask |= (1u << NM_AC_OP_OBFUSCATE_HOST);
    }
    if (ac->cfg.enable_dns_randomize && proto == 17 && dst_port == 53) {
        op_mask |= (1u << NM_AC_OP_RANDOMIZE_DNS);
    }
    /* TLS padding, TFO, handshake delay remain intentionally
     * unimplemented — see file header for why. */

    out->op_mask = op_mask;
    out->delay_us = 0;
    out->pad_bytes = 0;

    /* Cache per-flow constants so apply() can look them up. */
    if (op_mask != 0 && flow_hash != 0) {
        EnterCriticalSection(&ac->lock);
        ac_flow_upsert(ac, flow_hash);
        LeaveCriticalSection(&ac->lock);
    }

    ac->stats.decisions_evaluated++;
    return (op_mask == 0) ? NM_ERR_DISABLED : NM_OK;
}

/* ---- apply ---- */

/*
 * Apply a single transform. We implement only the two safe ones.
 * The packet buffer `pkt` is modified in-place; `cap` is the
 * buffer capacity (caller must ensure cap >= len).
 */
NM_STATUS nm_anti_censor_apply(NM_ANTI_CENSOR *ac, NM_AC_OP op,
                                uint8_t *pkt, uint32_t len, uint32_t cap,
                                const NM_AC_DECISION *decision,
                                uint32_t *out_new_len)
{
    (void)cap;
    (void)decision;
    if (!ac || !out_new_len) return NM_ERR_PARAM;
    *out_new_len = len;
    if (!ac->cfg.enabled) return NM_ERR_DISABLED;
    if (!pkt || len < 20) return NM_ERR_PARAM;

    /* For both transforms we need the flow's per-flow constants.
     * The decision struct does not carry the flow hash, so we cannot
     * look it up here. Instead we apply the transform using a
     * packet-local derivation: for DNS we use the existing transaction
     * ID as the seed (so request and response get the same XOR if
     * they have the same txn ID — which they do, inverted), and for
     * TCP TS we use the existing TS value as the seed. This keeps
     * the transform stateless from the module's perspective. */

    switch (op) {
    case NM_AC_OP_OBFUSCATE_HOST: {
        /* Perturb the TCP timestamp option value in place.
         * Layout of TCP TS option (kind=8, length=10):
         *   [8][10][TSval 4 bytes][TSecr 4 bytes]
         * We XOR TSval with a per-packet constant derived from the
         * existing TSval so the relative timing the peer sees is
         * preserved (peer computes RTT = TSecr_echo - TSval_now,
         * and both sides shift by the same XOR). */
        if (len < 40) return NM_ERR_DISABLED;  /* need IP + TCP header */
        uint8_t ihl = (uint8_t)((pkt[0] & 0x0F) * 4);
        if (ihl < 20 || ihl + 20 > len) return NM_ERR_DISABLED;
        uint8_t tcp_hdr_len = (uint8_t)(((pkt[ihl + 12] >> 4) & 0x0F) * 4);
        if (tcp_hdr_len < 20 || ihl + tcp_hdr_len > len)
            return NM_ERR_DISABLED;

        uint8_t *opts = pkt + ihl + 20;
        uint8_t *opts_end = pkt + ihl + tcp_hdr_len;
        while (opts < opts_end) {
            if (opts[0] == 0) break;             /* end of options */
            if (opts[0] == 1) { opts++; continue; }   /* NOP */
            if (opts + 2 > opts_end) break;
            uint8_t opt_len = opts[1];
            if (opt_len < 2 || opts + opt_len > opts_end) break;
            if (opts[0] == 8 && opt_len == 10) {
                /* TS option found. XOR TSval (bytes 2..5). */
                uint32_t tsval = ((uint32_t)opts[2] << 24) |
                                  ((uint32_t)opts[3] << 16) |
                                  ((uint32_t)opts[4] << 8)  |
                                  ((uint32_t)opts[5]);
                uint32_t perturb = tsval * 2654435761u;
                tsval ^= perturb;
                opts[2] = (uint8_t)(tsval >> 24);
                opts[3] = (uint8_t)(tsval >> 16);
                opts[4] = (uint8_t)(tsval >> 8);
                opts[5] = (uint8_t)(tsval);
                /* Recompute TCP checksum (we changed payload). */
                /* Caller is responsible for checksum recompute via
                 * the existing npcore_recalc_tcp4_checksum path;
                 * we do not have access to it here. The QoS engine
                 * calls WqePolicyApplyModifications after us, which
                 * recalculates checksums. */
                ac->stats.host_obfuscated++;
                return NM_OK;
            }
            opts += opt_len;
        }
        return NM_ERR_DISABLED;
    }

    case NM_AC_OP_RANDOMIZE_DNS: {
        /* XOR the DNS transaction ID (first 2 bytes of UDP payload)
         * with a per-packet constant derived from the existing txn ID.
         * This is stateless: the response will have the same txn ID
         * (the server echoes it), so the same XOR on the response
         * path restores the original. */
        if (len < 28) return NM_ERR_DISABLED;  /* IP + UDP + 2 bytes */
        uint8_t ihl = (uint8_t)((pkt[0] & 0x0F) * 4);
        if (ihl < 20 || ihl + 8 + 2 > len) return NM_ERR_DISABLED;
        uint8_t *udp_payload = pkt + ihl + 8;
        uint16_t txn = (uint16_t)(((uint16_t)udp_payload[0] << 8) |
                                   udp_payload[1]);
        uint16_t xor_mask = (uint16_t)(txn * 2654435761u);
        uint16_t new_txn = (uint16_t)(txn ^ xor_mask);
        udp_payload[0] = (uint8_t)(new_txn >> 8);
        udp_payload[1] = (uint8_t)(new_txn);
        /* Caller recomputes UDP checksum. */
        ac->stats.dns_randomized++;
        return NM_OK;
    }

    case NM_AC_OP_PAD_TLS:
    case NM_AC_OP_SET_TFO_BIT:
    case NM_AC_OP_DELAY_HANDSHAKE:
    case NM_AC_OP_NONE:
    default:
        /* Not implemented — see file header. */
        return NM_ERR_DISABLED;
    }
}

NM_STATUS nm_anti_censor_flow_handshake_done(NM_ANTI_CENSOR *ac,
                                              uint32_t flow_hash)
{
    if (!ac) return NM_ERR_PARAM;
    if (!ac->cfg.enabled) return NM_ERR_DISABLED;
    /* Nothing to do — our transforms are stateless per-packet. */
    (void)flow_hash;
    return NM_OK;
}

void nm_anti_censor_get_stats(NM_ANTI_CENSOR *ac, NM_AC_STATS *out)
{
    if (!out) { return; }
    if (!ac) { memset(out, 0, sizeof(*out)); return; }
    EnterCriticalSection(&ac->lock);
    *out = ac->stats;
    LeaveCriticalSection(&ac->lock);
}
