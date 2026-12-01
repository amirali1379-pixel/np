/*
 * Generated UDP engine — intentionally inert compatibility layer.
 *
 * The previous implementation treated IPv4 Identification as a UDP
 * sequence/ACK number and connected UDP flows to a TCP reliability state
 * machine. That is not a valid UDP reliability protocol. Its "multipath"
 * helper only copied packets; it did not transmit them through another
 * physical interface.
 *
 * Keep the API stable for now, but do not record, retransmit, duplicate,
 * rewrite, or inject packets. A future implementation needs an explicit
 * application-level protocol and a real second-interface send path.
 */

#include "wqe_nm_common.h"
#include "../../include/np/windivert_np_udp_engine.h"
#include "wqe_nm_config.h"
#include <stdlib.h>

struct NM_UDP_ENGINE {
    NM_UDP_RELIABILITY_CONFIG cfg_rel;
    NM_UDP_MULTIPATH_CONFIG   cfg_mp;
};

NM_STATUS nm_udp_engine_init(NM_UDP_ENGINE **out, const char *config_path)
{
    if (!out) return NM_ERR_PARAM;
    *out = NULL;

    NM_UDP_ENGINE *eng = (NM_UDP_ENGINE *)calloc(1, sizeof(*eng));
    if (!eng) return NM_ERR_NOMEM;

    NM_CONFIG full;
    if (nm_config_load(config_path, &full) == NM_OK) {
        eng->cfg_rel = full.udp_reliability;
        eng->cfg_mp = full.udp_multipath;
    }

    /* Deliberately inert even if an INI file requests Enabled=1. */
    eng->cfg_rel.enabled = 0;
    eng->cfg_mp.enabled = 0;
    *out = eng;
    return NM_OK;
}

void nm_udp_engine_shutdown(NM_UDP_ENGINE *eng)
{
    free(eng);
}

NM_STATUS nm_udp_engine_enable_flow(NM_UDP_ENGINE *eng, uint32_t flow_hash,
                                     uint8_t proto, uint16_t dst_port)
{
    (void)eng; (void)flow_hash; (void)proto; (void)dst_port;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_udp_engine_disable_flow(NM_UDP_ENGINE *eng, uint32_t flow_hash)
{
    (void)eng; (void)flow_hash;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_udp_engine_on_outbound(NM_UDP_ENGINE *eng,
                                     const uint8_t *raw, uint32_t len,
                                     uint32_t flow_hash, uint32_t line_id)
{
    (void)eng; (void)raw; (void)len; (void)flow_hash; (void)line_id;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_udp_engine_on_inbound(NM_UDP_ENGINE *eng,
                                    const uint8_t *raw, uint32_t len,
                                    uint32_t flow_hash, uint32_t line_id)
{
    (void)eng; (void)raw; (void)len; (void)flow_hash; (void)line_id;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_udp_engine_collect_retx(NM_UDP_ENGINE *eng,
                                      NM_UDP_RETX_DESC *out_descs,
                                      uint32_t max_descs,
                                      uint32_t *out_count)
{
    (void)eng; (void)out_descs; (void)max_descs;
    if (!out_count) return NM_ERR_PARAM;
    *out_count = 0;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_udp_engine_multipath_duplicate(NM_UDP_ENGINE *eng,
                                             const uint8_t *raw, uint32_t len,
                                             uint32_t flow_hash,
                                             uint8_t **out_copy,
                                             uint32_t *out_copy_len,
                                             uint32_t *out_alt_line_id)
{
    (void)eng; (void)raw; (void)len; (void)flow_hash;
    if (!out_copy || !out_copy_len || !out_alt_line_id)
        return NM_ERR_PARAM;
    *out_copy = NULL;
    *out_copy_len = 0;
    *out_alt_line_id = 0;
    return NM_ERR_DISABLED;
}