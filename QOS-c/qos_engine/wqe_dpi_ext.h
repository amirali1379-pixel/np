/*
 * Generated DPI extension — passive SNI classification only.
 *
 * JA4, TCP reassembly, and SNI packet splitting are disabled. The former
 * reassembler did not track TCP sequence/overlap, JA4 was incomplete, and
 * SNI splitting could duplicate bytes and corrupt TCP sequence space.
 * Classification is read-only and never modifies packets.
 */

#ifndef NM_DPI_EXT_H
#define NM_DPI_EXT_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NM_SNI_CAT_UNKNOWN     = 0,
    NM_SNI_CAT_UNCENSORED  = 1,
    NM_SNI_CAT_CENSORED    = 2,
    NM_SNI_CAT_GAMING      = 3,
    NM_SNI_CAT_STREAMING   = 4,
    NM_SNI_CAT_DOMESTIC    = 5,
} NM_SNI_CATEGORY;

typedef struct NM_DPI_EXT NM_DPI_EXT;

NM_STATUS nm_dpi_ext_init(NM_DPI_EXT **out, const char *config_path);
void nm_dpi_ext_shutdown(NM_DPI_EXT *ext);

/* Returns NM_ERR_UNSUPPORTED until a complete JA4 implementation is tested. */
NM_STATUS nm_dpi_ext_compute_ja4(const uint8_t *tls_payload, uint32_t len,
                                  char out_hash[37]);

/* Read-only SNI classification using the configured domain lists. */
NM_SNI_CATEGORY nm_dpi_ext_classify_sni(NM_DPI_EXT *ext, const char *sni);

/* Always returns NM_ERR_DISABLED and sets out_buf=NULL/out_len=0. */
NM_STATUS nm_dpi_ext_feed_reasm(NM_DPI_EXT *ext,
                                 uint32_t flow_hash, uint8_t proto,
                                 const uint8_t *payload, uint32_t len,
                                 int is_first,
                                 uint8_t **out_buf, uint32_t *out_len);

/* Always returns NM_ERR_DISABLED; neither packet buffer is modified. */
NM_STATUS nm_dpi_ext_split_for_anti_dpi(NM_DPI_EXT *ext,
                                         uint8_t *in_pkt, uint32_t in_len,
                                         uint8_t *out_seg2,
                                         uint32_t out_seg2_cap,
                                         uint32_t *out_seg1_len,
                                         uint32_t *out_seg2_len);

#ifdef __cplusplus
}
#endif

#endif /* NM_DPI_EXT_H */
