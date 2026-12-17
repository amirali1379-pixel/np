/*
 * Generated scheduler extension — pass-through compatibility API.
 *
 * This module does not bypass CAKE/WQE and does not hold or re-emit packets.
 * decide() always selects PASS_THROUGH; submit()/tick() are disabled. The
 * existing Relay/WQE/CAKE scheduler remains the only packet owner.
 */

#ifndef NM_SCHED_EXT_H
#define NM_SCHED_EXT_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NM_SCHED_EXT NM_SCHED_EXT;

typedef enum {
    NM_SCHED_PASS_THROUGH = 0,
    NM_SCHED_FASTLANE = 1,
    NM_SCHED_DEADLINE = 2,
} NM_SCHED_ACTION;

typedef struct {
    uint8_t *pkt_data;
    uint32_t pkt_len;
    uint32_t flow_hash;
    uint32_t line_id;
    uint64_t enqueued_ms;
    uint64_t deadline_ms;
} NM_SCHED_OVERDUE;

typedef struct {
    uint64_t fastlane_bypass;
    uint64_t deadline_submitted;
    uint64_t deadline_overdue_fallback;
    uint64_t passthrough;
} NM_SCHED_EXT_STATS;

NM_STATUS nm_sched_ext_init(NM_SCHED_EXT **out, const char *config_path);
void nm_sched_ext_shutdown(NM_SCHED_EXT *ext);

/* Always returns NM_OK with PASS_THROUGH and deadline=0. */
NM_STATUS nm_sched_ext_decide(NM_SCHED_EXT *ext,
                               uint8_t proto, uint16_t src_port,
                               uint16_t dst_port, int is_outbound,
                               uint32_t payload_len, uint32_t flow_hash,
                               NM_SCHED_ACTION *out_action,
                               uint64_t *out_deadline_ms);

/* Disabled; caller retains packet ownership. */
NM_STATUS nm_sched_ext_submit(NM_SCHED_EXT *ext,
                               uint8_t *pkt_data, uint32_t pkt_len,
                               uint32_t flow_hash, uint32_t line_id,
                               uint64_t deadline_ms);

/* Disabled; returns out_count=0. */
NM_STATUS nm_sched_ext_tick(NM_SCHED_EXT *ext, uint64_t now_ms,
                             NM_SCHED_OVERDUE *out, uint32_t max_out,
                             uint32_t *out_count);

void nm_sched_ext_get_stats(NM_SCHED_EXT *ext, NM_SCHED_EXT_STATS *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_SCHED_EXT_H */
