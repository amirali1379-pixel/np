/*
 * Generated MTU activator — inert compatibility API.
 *
 * Arbitrary packet padding is not a valid PLPMTUD probe. A correct probe
 * must preserve protocol lengths/checksums and correlate the corresponding
 * network-layer feedback. The existing NP PLPMTUD and MTU manager remain
 * authoritative. This API never emits or modifies packets; get_mss returns
 * the caller-provided fallback unchanged.
 */

#ifndef NM_MTU_ACTIVATOR_H
#define NM_MTU_ACTIVATOR_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NM_MTU_ACTIVATOR NM_MTU_ACTIVATOR;

typedef struct {
    uint8_t  *pkt_data;
    uint32_t  pkt_len;
    uint32_t  dst_ip;
    uint32_t  probe_seq;
    uint16_t  probe_size;
    uint32_t  line_id;
} NM_MTU_PROBE_DESC;

NM_STATUS nm_mtu_activator_init(NM_MTU_ACTIVATOR **out, const char *config_path);
void nm_mtu_activator_shutdown(NM_MTU_ACTIVATOR *act);

NM_STATUS nm_mtu_activator_on_send(NM_MTU_ACTIVATOR *act,
                                    uint32_t dst_ip, uint32_t pkt_size,
                                    uint32_t seq, int is_tcp);
NM_STATUS nm_mtu_activator_cache_outbound(NM_MTU_ACTIVATOR *act,
                                            uint32_t dst_ip,
                                            const uint8_t *raw, uint32_t len);
NM_STATUS nm_mtu_activator_on_ack(NM_MTU_ACTIVATOR *act,
                                   uint32_t src_ip, uint32_t ack_seq,
                                   int is_tcp);

/* Always returns fallback until a verified adapter to NP MTU APIs exists. */
uint16_t nm_mtu_activator_get_mss(NM_MTU_ACTIVATOR *act,
                                   uint32_t dst_ip, uint16_t dst_port,
                                   uint16_t fallback);

/* Always returns NM_ERR_DISABLED and sets out_count to zero. */
NM_STATUS nm_mtu_activator_tick(NM_MTU_ACTIVATOR *act, uint64_t now_ms,
                                 NM_MTU_PROBE_DESC *out_descs,
                                 uint32_t max_descs,
                                 uint32_t *out_count);

NM_STATUS nm_mtu_activator_mark_blackhole(NM_MTU_ACTIVATOR *act,
                                           uint32_t dst_ip);

#ifdef __cplusplus
}
#endif

#endif /* NM_MTU_ACTIVATOR_H */
