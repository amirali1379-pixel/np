/*
 * windivert_mt_shard.c
 *
 * Packet classification and sharding for MT.
 *
 * Responsibilities:
 *
 *   1. wdmt_is_gaming_packet() — decide whether a packet is
 *      gaming traffic, using ONLY the port ranges configured in
 *      [MTDynamic] (GamingUdpPortRanges / GamingTcpPortRanges).
 *
 *   2. wdmt_classify_pool() — map a packet to a pool id:
 *        Gaming + outbound  → GAMING_OUT
 *        Gaming + inbound   → GAMING_IN
 *        UDP (non-gaming)   → UDP
 *        other              → TCP_OTHER
 *
 *   3. wdmt_shard_index_dynamic() — rendezvous (HRW) hashing over
 *      the 5-tuple flow key to pick a table from a dynamic pool.
 *      The HRW property guarantees that when a table is added or
 *      removed, only flows whose top-score table changed get
 *      remapped. This is critical for preserving flow affinity
 *      across rebalance cycles.
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdint.h>

#ifndef UINT32_MAX
#define UINT32_MAX ((UINT32)0xFFFFFFFFu)
#endif

#include "windivert_mt.h"
#include "windivert_mt_internal.h"
#include "windivert_parser.h"
#include "windivert_config.h"

/* ============================================================ */
/* Port-in-ranges helper (local, self-contained)                */
/* ============================================================ */

static int wdmt_port_in_ranges(UINT16 port,
                                const WINDIVERT_PORT_RANGE *ranges,
                                UINT32 count)
{
    UINT32 i;
    if (!ranges || count == 0) return 0;
    for (i = 0; i < count; i++) {
        if (port >= ranges[i].Start && port <= ranges[i].End)
            return 1;
    }
    return 0;
}

/* ============================================================ */
/* Gaming detection                                             */
/* ============================================================ */

/*
 * wdmt_is_gaming_packet — TRUE iff either src or dst port falls
 * into one of the gaming port ranges for the packet's protocol.
 *
 * Uses:
 *   - info->HasUDP + cfg->Mt.GamingUdpPortRanges
 *   - info->HasTCP + cfg->Mt.GamingTcpPortRanges
 *
 * ICMP is never gaming traffic.
 * Fragments with unknown L4 are never gaming.
 */
BOOL wdmt_is_gaming_packet(const WINDIVERT_PACKET_INFO *info,
                            const WINDIVERT_CONFIG *cfg)
{
    if (!info || !cfg) return FALSE;
    if (!cfg->Mt.Enabled) return FALSE;

    if (info->HasUDP) {
        if (wdmt_port_in_ranges(info->SrcPort,
                                 cfg->Mt.GamingUdpPortRanges,
                                 cfg->Mt.GamingUdpPortRangeCount) ||
            wdmt_port_in_ranges(info->DstPort,
                                 cfg->Mt.GamingUdpPortRanges,
                                 cfg->Mt.GamingUdpPortRangeCount))
            return TRUE;
    }

    if (info->HasTCP) {
        if (wdmt_port_in_ranges(info->SrcPort,
                                 cfg->Mt.GamingTcpPortRanges,
                                 cfg->Mt.GamingTcpPortRangeCount) ||
            wdmt_port_in_ranges(info->DstPort,
                                 cfg->Mt.GamingTcpPortRanges,
                                 cfg->Mt.GamingTcpPortRangeCount))
            return TRUE;
    }

    return FALSE;
}

/* ============================================================ */
/* Pool classification                                          */
/* ============================================================ */

/*
 * wdmt_classify_pool — pick the pool for a packet.
 *
 *   Gaming + outbound  → GAMING_OUT  (dedicated CPU)
 *   Gaming + inbound   → GAMING_IN   (dedicated CPU)
 *   UDP  + non-gaming  → UDP
 *   TCP  + non-gaming  → TCP_OTHER
 *   Neither            → TCP_OTHER  (safe default; ICMP etc.)
 */
UINT32 wdmt_classify_pool(const WINDIVERT_PACKET_INFO *info,
                           BOOL outbound,
                           const WINDIVERT_CONFIG *cfg)
{
    if (wdmt_is_gaming_packet(info, cfg)) {
        return outbound ? WINDIVERT_MT_POOL_GAMING_OUT
                        : WINDIVERT_MT_POOL_GAMING_IN;
    }
    if (info->HasUDP) return WINDIVERT_MT_POOL_UDP;
    return WINDIVERT_MT_POOL_TCP_OTHER;
}

/* ============================================================ */
/* Flow key hashing                                             */
/* ============================================================ */

/*
 * FNV-1a over the 5-tuple. We use 64-bit hashing for the
 * rendezvous stage to avoid collisions across the typical
 * 4–64 table range.
 */
static UINT64 wdmt_hash_flow_key(const WINDIVERT_FLOW_KEY *k)
{
    UINT64 h = 0xcbf29ce484222325ull;

    h ^= ((UINT64)k->SrcAddr[0] << 32) | k->SrcAddr[1];
    h *= 0x100000001b3ull;
    h ^= ((UINT64)k->SrcAddr[2] << 32) | k->SrcAddr[3];
    h *= 0x100000001b3ull;

    h ^= ((UINT64)k->DstAddr[0] << 32) | k->DstAddr[1];
    h *= 0x100000001b3ull;
    h ^= ((UINT64)k->DstAddr[2] << 32) | k->DstAddr[3];
    h *= 0x100000001b3ull;

    h ^= ((UINT64)k->SrcPort << 16) | k->DstPort;
    h *= 0x100000001b3ull;

    h ^= (UINT64)k->Protocol;
    h *= 0x100000001b3ull;

    return h;
}

/*
 * Per-table seed. Deterministic given the table id, so that the
 * same flow always maps to the same table for a fixed membership
 * list. Uses splitmix64 finalization to spread the seed well.
 */
static UINT64 wdmt_table_seed(UINT32 table_id)
{
    UINT64 h = (UINT64)table_id + 0x9E3779B97F4A7C15ull;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    h = h ^ (h >> 31);
    return h;
}

/* ============================================================ */
/* Rendezvous (HRW) hashing                                     */
/* ============================================================ */

/*
 * wdmt_shard_index_dynamic — pick a table id from a dynamic set.
 *
 * Rendezvous (HRW) hashing:
 *
 *   For each candidate table t in the pool:
 *       score(t) = mix(hash(flow) XOR seed(t))
 *   Pick argmax(score).
 *
 *   The key property: when a table is removed from the pool,
 *   only flows for which that table was the argmax get remapped.
 *   All other flows keep their previous table. This preserves
 *   flow affinity across rebalance cycles — a crucial property
 *   for gaming where a single flow must stick to one CPU.
 *
 * If shard_mode is ROUND_ROBIN, we ignore the flow and cycle
 * through the pool — useful for testing but NOT recommended for
 * gaming (breaks flow affinity).
 *
 * If the packet has no 5-tuple (e.g. ICMP with no ports, or
 * unrecognized L4), we fall back to a round-robin pick.
 *
 * Returns UINT32_MAX if table_count == 0.
 */
UINT32 wdmt_shard_index_dynamic(const WINDIVERT_PACKET_INFO *info,
                                 const UINT32 *table_ids,
                                 UINT32 table_count,
                                 UINT32 shard_mode)
{
    static volatile LONG rr = 0;
    WINDIVERT_FLOW_KEY key;
    UINT64 base;
    UINT32 best;
    UINT64 best_score;
    UINT32 i;

    if (!table_ids || table_count == 0) return UINT32_MAX;
    if (table_count == 1) return table_ids[0];

    /* ─── Round-robin mode ─── */
    if (shard_mode == WINDIVERT_SHARD_ROUND_ROBIN || !info) {
        LONG v = InterlockedIncrement(&rr);
        return table_ids[(UINT32)v % table_count];
    }

    /* ─── Build flow key ─── */
    if (!WinDivertParserMakeFlowKey(info, &key)) {
        LONG v = InterlockedIncrement(&rr);
        return table_ids[(UINT32)v % table_count];
    }

    base = wdmt_hash_flow_key(&key);

    /* ─── HRW argmax ─── */
    best        = table_ids[0];
    best_score  = 0;

    for (i = 0; i < table_count; i++) {
        UINT64 s = base ^ wdmt_table_seed(table_ids[i]);

        /* splitmix64 finalizer for good spread */
        s ^= (s >> 33);
        s *= 0xff51afd7ed558ccdull;
        s ^= (s >> 33);

        if (i == 0 || s > best_score) {
            best_score = s;
            best       = table_ids[i];
        }
    }

    return best;
}