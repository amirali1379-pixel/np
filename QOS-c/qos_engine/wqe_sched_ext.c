/*
 * Generated scheduler extension — inert pass-through compatibility layer.
 *
 * The prior design bypassed the existing CAKE/WQE queue for game UDP and
 * introduced a separate deadline queue whose fallback could emit packets
 * outside the established scheduler ownership path. That can create bursts,
 * reorder traffic, or bypass queue management. This module now always lets
 * the existing scheduler make the decision and never takes packet ownership.
 */

#include "wqe_nm_common.h"
#include "wqe_sched_ext.h"
#include <stdlib.h>
#include <string.h>

struct NM_SCHED_EXT {
    uint8_t reserved;
};

NM_STATUS nm_sched_ext_init(NM_SCHED_EXT **out, const char *config_path)
{
    NM_SCHED_EXT *ext;
    (void)config_path;
    if (!out) return NM_ERR_PARAM;
    *out = NULL;
    ext = (NM_SCHED_EXT *)calloc(1, sizeof(*ext));
    if (!ext) return NM_ERR_NOMEM;
    *out = ext;
    return NM_OK;
}

void nm_sched_ext_shutdown(NM_SCHED_EXT *ext)
{
    free(ext);
}

NM_STATUS nm_sched_ext_decide(NM_SCHED_EXT *ext,
                               uint8_t proto, uint16_t src_port,
                               uint16_t dst_port, int is_outbound,
                               uint32_t payload_len, uint32_t flow_hash,
                               NM_SCHED_ACTION *out_action,
                               uint64_t *out_deadline_ms)
{
    (void)proto; (void)src_port; (void)dst_port; (void)is_outbound;
    (void)payload_len; (void)flow_hash;
    if (!ext || !out_action) return NM_ERR_PARAM;
    *out_action = NM_SCHED_PASS_THROUGH;
    if (out_deadline_ms) *out_deadline_ms = 0;
    return NM_OK;
}

NM_STATUS nm_sched_ext_submit(NM_SCHED_EXT *ext,
                               uint8_t *pkt_data, uint32_t pkt_len,
                               uint32_t flow_hash, uint32_t line_id,
                               uint64_t deadline_ms)
{
    (void)pkt_data; (void)pkt_len; (void)flow_hash;
    (void)line_id; (void)deadline_ms;
    if (!ext) return NM_ERR_PARAM;
    /* Caller retains packet ownership; no side queue is created. */
    return NM_ERR_DISABLED;
}

NM_STATUS nm_sched_ext_tick(NM_SCHED_EXT *ext, uint64_t now_ms,
                             NM_SCHED_OVERDUE *out, uint32_t max_out,
                             uint32_t *out_count)
{
    (void)now_ms; (void)out; (void)max_out;
    if (!ext || !out_count) return NM_ERR_PARAM;
    *out_count = 0;
    return NM_ERR_DISABLED;
}

void nm_sched_ext_get_stats(NM_SCHED_EXT *ext, NM_SCHED_EXT_STATS *out)
{
    (void)ext;
    if (out) memset(out, 0, sizeof(*out));
}
