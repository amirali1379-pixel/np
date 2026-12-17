/*
 * Generated anti-censorship API — inert compatibility layer.
 *
 * No packet transforms are enabled or implemented here. The earlier DNS
 * transaction-ID rewrite lacked response restoration, the TFO bit was not
 * encoded as a TCP option, and TLS padding assumed packet-local records.
 * These operations could corrupt unrelated traffic. Use passive diagnostics
 * to investigate ISP filtering; do not rewrite game packets.
 */

#ifndef NM_ANTI_CENSOR_H
#define NM_ANTI_CENSOR_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NM_ANTI_CENSOR NM_ANTI_CENSOR;

typedef enum {
    NM_AC_OP_NONE             = 0,
    NM_AC_OP_PAD_TLS          = 1,
    NM_AC_OP_OBFUSCATE_HOST   = 2,
    NM_AC_OP_RANDOMIZE_DNS    = 3,
    NM_AC_OP_SET_TFO_BIT      = 4,
    NM_AC_OP_DELAY_HANDSHAKE  = 5,
} NM_AC_OP;

typedef struct {
    uint32_t op_mask;
    uint32_t delay_us;
    uint16_t pad_bytes;
} NM_AC_DECISION;

typedef struct {
    uint64_t decisions_evaluated;
    uint64_t tls_padded;
    uint64_t host_obfuscated;
    uint64_t dns_randomized;
    uint64_t tfo_set;
    uint64_t handshake_delays;
} NM_AC_STATS;

NM_STATUS nm_anti_censor_init(NM_ANTI_CENSOR **out, const char *config_path);
void nm_anti_censor_shutdown(NM_ANTI_CENSOR *ac);

/* Always zeroes out and returns NM_ERR_DISABLED. */
NM_STATUS nm_anti_censor_decide(NM_ANTI_CENSOR *ac,
                                 uint8_t proto, uint16_t dst_port,
                                 uint32_t flow_hash, const char *sni,
                                 uint8_t sni_category,
                                 const uint8_t *payload, uint32_t payload_len,
                                 NM_AC_DECISION *out);

/* Never modifies pkt; sets out_new_len=len and returns NM_ERR_DISABLED. */
NM_STATUS nm_anti_censor_apply(NM_ANTI_CENSOR *ac, NM_AC_OP op,
                                uint8_t *pkt, uint32_t len, uint32_t cap,
                                const NM_AC_DECISION *decision,
                                uint32_t *out_new_len);

NM_STATUS nm_anti_censor_flow_handshake_done(NM_ANTI_CENSOR *ac,
                                              uint32_t flow_hash);
void nm_anti_censor_get_stats(NM_ANTI_CENSOR *ac, NM_AC_STATS *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_ANTI_CENSOR_H */
