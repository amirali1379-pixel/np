#ifndef __WINDIVERT_NP_RELIABILITY_H
#define __WINDIVERT_NP_RELIABILITY_H

#include "windivert_np.h"
#include "windivert_np_config.h"


#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_REL_MAX_FLOWS      1024u
#define WDNP_REL_MAX_SEGMENTS   256u
#define WDNP_REL_ACK_MAGIC      0xACu

/* ============================================================ */
/* Segment                                                       */
/* ============================================================ */

typedef struct {
    UINT64          Seq;
    UINT8          *Data;           /* NP allocator-owned; release via nprel_free */
    UINT            DataLen;
    UINT64          FirstSentMs;
    UINT64          LastSentMs;
    UINT32          RetransmitCount;
    BOOL            FastRetransmit;
    UINT32          DupAckCount;
    BOOL            InUse;
} WDNP_REL_SEGMENT;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    WDNP_REL_SEGMENT Segments[WDNP_REL_MAX_SEGMENTS];
    UINT32          SegmentCount;

    double          Srtt;
    double          Rttvar;
    double          Rto;
    UINT64          LastAckSeq;
    BOOL            HasLastAck;
    UINT64          LastUpdateMs;
} WDNP_REL_FLOW;

/* ============================================================ */
/* Engine                                                        */
/* ============================================================ */

typedef struct WDNP_RELIABILITY {
    WDNP_CONFIG        *Cfg;
    WDNP_REL_FLOW       Flows[WDNP_REL_MAX_FLOWS];
    UINT32              FlowCount;

    /* ★★ Pool for segment data (اختیاری — NULL = heap) */
    struct WDNP_POOL_SET *Pool;

    CRITICAL_SECTION    Lock;
} WDNP_RELIABILITY;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpReliabilityInit(WDNP_RELIABILITY *r, WDNP_CONFIG *cfg);
VOID   WdnpReliabilityDestroy(WDNP_RELIABILITY *r);

/* Free a buffer returned by the legacy UINT8** APIs (NP allocator ownership). */
VOID   WdnpReliabilityFreePayload(WDNP_RELIABILITY *r, UINT8 *payload);

/*
 * Record a sent segment. If the flow's send-buffer is full, the
 * OLDEST segment is dropped (and NOT added to the caller's output).
 */
VOID   WdnpReliabilityOnPacketSent(WDNP_RELIABILITY *r,
                                    const WDNP_FLOW_KEY *k,
                                    UINT64 seq,
                                    const UINT8 *data,
                                    UINT data_len);

/*
 * Process an incoming ACK.
 *   - acked_out       receives segments whose data was acknowledged
 *                     (cumulative ACK + SACK). Caller frees each Data.
 *   - retransmit_out  receives segments that should be retransmitted.
 *                     Caller frees each Data.
 * Returns the number of acked + retransmitted segments combined.
 */
UINT32 WdnpReliabilityOnAckReceived(WDNP_RELIABILITY *r,
                                     const WDNP_FLOW_KEY *k,
                                     UINT64 ack_seq,
                                     const UINT64 *sack_blocks,  /* pairs */
                                     UINT32 sack_pair_count,
                                     UINT8 **acked_out,
                                     UINT32 acked_cap,
                                     UINT8 **retransmit_out,
                                     UINT32 retransmit_cap);

/* Metadata-safe ACK processing for Relay reinjection. Acknowledged segment
 * storage is freed by NP using its matching allocator; retransmit copies are
 * HeapAlloc-owned and returned with tuple, sequence and exact length. */
UINT32 WdnpReliabilityOnAckReceivedEx(WDNP_RELIABILITY *r,
                                       const WDNP_FLOW_KEY *k,
                                       UINT64 ack_seq,
                                       const UINT64 *sack_blocks,
                                       UINT32 sack_pair_count,
                                       WDNP_RETX_PACKET *retransmit_out,
                                       UINT32 retransmit_cap,
                                       double *rtt_sample_ms);

/*
 * Build a 10-byte ACK payload into `out` (>= 10 bytes).
 * Returns the number of bytes written.
 */
UINT   WdnpReliabilityBuildAck(const WDNP_FLOW_KEY *k,
                                 UINT64 ack_seq,
                                 UINT8 *out,
                                 UINT out_cap);

/*
 * Parse an ACK. Returns TRUE on success and fills *out_ack_seq.
 */
BOOL   WdnpReliabilityParseAck(const UINT8 *payload,
                                UINT len,
                                UINT64 *out_ack_seq);

/* Remove all state for a flow. */
VOID   WdnpReliabilityCleanupFlow(WDNP_RELIABILITY *r,
                                   const WDNP_FLOW_KEY *k);

/* Legacy payload-only API. Each returned pointer uses the NP allocator
 * and must be released with WdnpReliabilityFreePayload. */
UINT32 WdnpReliabilityCollectRetransmits(WDNP_RELIABILITY *r,
                                          UINT64 now_ms,
                                          UINT8 **out,
                                          UINT32 out_cap);

/* Relay-safe API: HeapAlloc copies with tuple, sequence and exact length. */
UINT32 WdnpReliabilityCollectRetransmitsEx(WDNP_RELIABILITY *r,
                                            UINT64 now_ms,
                                            WDNP_RETX_PACKET *out,
                                            UINT32 out_cap);
										  
/* ★★ Extended — Pool integration */
VOID   WdnpReliabilitySetPool(WDNP_RELIABILITY *r, void *pool);

/* ============================================================ */
/* ★ XOR-FEC — NEW                                               */
/* ============================================================ */

#define WDNP_FEC_MAX_PAYLOAD  1400

typedef struct {
    WDNP_FLOW_KEY Key;
    UINT8         Buffer[WDNP_FEC_MAX_PAYLOAD];
    UINT          Len;
    UINT32        Count;
    BOOL          InUse;
} WDNP_FEC_STATE;

/*
 * Feed an outgoing data packet to the FEC encoder.
 * When `ratio` packets have accumulated, a parity packet is emitted
 * (returns heap-allocated buffer via *parity_out; caller frees).
 *
 * ratio == 0 → disabled, returns without emitting.
 */
VOID WdnpFecOnSend(const WDNP_FLOW_KEY *k,
                    const UINT8 *data, UINT len,
                    UINT32 ratio,
                    UINT8 **parity_out, UINT *parity_len);

/*
 * Rebuild a lost packet using the parity buffer.
 * Caller provides parity + the K-1 known packets.
 */
VOID WdnpFecRecover(const WDNP_FLOW_KEY *k,
                     const UINT8 *parity, UINT parity_len,
                     UINT8 *out, UINT *out_len);

#ifdef __cplusplus
}
#endif
#endif