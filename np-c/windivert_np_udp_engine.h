/*
 * Generated UDP engine — inert compatibility API.
 *
 * The NP reliability implementation is TCP-specific. It cannot supply
 * reliable delivery for arbitrary UDP game traffic; IPv4 ID is not a UDP
 * sequence/ACK field. The previous generated multipath routine only copied
 * packets and did not implement alternate-NIC transmission.
 *
 * All entry points below currently return NM_ERR_DISABLED. They never
 * inspect, rewrite, retransmit, duplicate, or inject game packets.
 */

#ifndef NM_UDP_ENGINE_H
#define NM_UDP_ENGINE_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NM_UDP_ENGINE NM_UDP_ENGINE;

typedef struct {
    uint32_t flow_hash;
    uint32_t seq;
    uint8_t *pkt_data;
    uint32_t pkt_len;
    uint32_t line_id;
    uint8_t reason;
} NM_UDP_RETX_DESC;

NM_STATUS nm_udp_engine_init(NM_UDP_ENGINE **out, const char *config_path);
void nm_udp_engine_shutdown(NM_UDP_ENGINE *eng);

NM_STATUS nm_udp_engine_enable_flow(NM_UDP_ENGINE *eng, uint32_t flow_hash,
                                     uint8_t proto, uint16_t dst_port);
NM_STATUS nm_udp_engine_disable_flow(NM_UDP_ENGINE *eng, uint32_t flow_hash);

NM_STATUS nm_udp_engine_on_outbound(NM_UDP_ENGINE *eng,
                                     const uint8_t *raw, uint32_t len,
                                     uint32_t flow_hash, uint32_t line_id);
NM_STATUS nm_udp_engine_on_inbound(NM_UDP_ENGINE *eng,
                                    const uint8_t *raw, uint32_t len,
                                    uint32_t flow_hash, uint32_t line_id);

NM_STATUS nm_udp_engine_collect_retx(NM_UDP_ENGINE *eng,
                                      NM_UDP_RETX_DESC *out_descs,
                                      uint32_t max_descs,
                                      uint32_t *out_count);

NM_STATUS nm_udp_engine_multipath_duplicate(NM_UDP_ENGINE *eng,
                                             const uint8_t *raw, uint32_t len,
                                             uint32_t flow_hash,
                                             uint8_t **out_copy,
                                             uint32_t *out_copy_len,
                                             uint32_t *out_alt_line_id);

#ifdef __cplusplus
}
#endif

#endif /* NM_UDP_ENGINE_H */
