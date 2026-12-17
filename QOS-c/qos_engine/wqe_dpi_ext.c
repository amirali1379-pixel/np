/*
 * Generated DPI extension — passive SNI classification only.
 *
 * The generated TCP reassembler did not track TCP sequence numbers,
 * overlap, retransmission, or out-of-order segments. Its JA4 routine was
 * incomplete, and its SNI splitter duplicated original payload bytes
 * while changing TCP sequence numbers. Those operations are not safe.
 *
 * This replacement preserves the API but disables JA4 claims, TCP
 * reassembly, and all packet splitting/rewriting. Domain classification
 * is read-only and never touches packets.
 */

#include "wqe_nm_common.h"
#include "wqe_dpi_ext.h"
#include "wqe_nm_config.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

struct NM_DPI_EXT {
    NM_DPI_EXT_CONFIG cfg;
};

static int ascii_case_equal(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

static int domain_suffix_match(const char *sni, const char *suffix,
                               int include_apex)
{
    size_t sl, nl;
    if (!sni || !suffix || !*sni || !*suffix) return 0;
    sl = strlen(sni);
    nl = strlen(suffix);
    if (sl == nl) return include_apex && ascii_case_equal(sni, suffix);
    if (sl < nl || sni[sl - nl - 1] != '.') return 0;
    return ascii_case_equal(sni + sl - nl, suffix);
}

static int domain_matches(const char *pattern, const char *sni)
{
    if (!pattern || !sni || !*pattern || !*sni) return 0;
    if (pattern[0] == '*' && pattern[1] == '.')
        return domain_suffix_match(sni, pattern + 2, 1);
    if (pattern[0] == '.')
        return domain_suffix_match(sni, pattern + 1, 0);
    return ascii_case_equal(pattern, sni) ||
           domain_suffix_match(sni, pattern, 0);
}

static int domain_in_csv(const char *csv, const char *sni)
{
    const char *p;
    if (!csv || !*csv || !sni || !*sni) return 0;
    p = csv;
    while (*p) {
        char item[256];
        size_t n = 0;
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        while (p[n] && p[n] != ',') ++n;
        if (n >= sizeof(item)) n = sizeof(item) - 1;
        memcpy(item, p, n);
        item[n] = 0;
        while (n > 0 && (item[n - 1] == ' ' || item[n - 1] == '\t'))
            item[--n] = 0;
        if (n && domain_matches(item, sni)) return 1;
        p += n;
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
    }
    return 0;
}

NM_STATUS nm_dpi_ext_init(NM_DPI_EXT **out, const char *config_path)
{
    NM_DPI_EXT *ext;
    NM_CONFIG full;
    if (!out) return NM_ERR_PARAM;
    *out = NULL;

    ext = (NM_DPI_EXT *)calloc(1, sizeof(*ext));
    if (!ext) return NM_ERR_NOMEM;
    if (nm_config_load(config_path, &full) == NM_OK)
        ext->cfg = full.dpi_ext;

    /* Never enable packet inspection/transforms from this generated layer. */
    ext->cfg.enable_reassembly = 0;
    ext->cfg.enable_ja4 = 0;
    ext->cfg.enable_sni_frag = 0;
    *out = ext;
    return NM_OK;
}

void nm_dpi_ext_shutdown(NM_DPI_EXT *ext)
{
    free(ext);
}

NM_STATUS nm_dpi_ext_compute_ja4(const uint8_t *tls_payload, uint32_t len,
                                  char out_hash[37])
{
    (void)tls_payload;
    (void)len;
    if (out_hash) out_hash[0] = 0;
    return NM_ERR_UNSUPPORTED;
}

NM_SNI_CATEGORY nm_dpi_ext_classify_sni(NM_DPI_EXT *ext, const char *sni)
{
    size_t sni_len, tld_len;
    if (!ext || !sni || !*sni) return NM_SNI_CAT_UNKNOWN;

    if (ext->cfg.domestic_tld[0]) {
        sni_len = strlen(sni);
        tld_len = strlen(ext->cfg.domestic_tld);
        if (sni_len >= tld_len &&
            ascii_case_equal(sni + sni_len - tld_len,
                             ext->cfg.domestic_tld))
            return NM_SNI_CAT_DOMESTIC;
    }
    if (domain_in_csv(ext->cfg.gaming_domains, sni))
        return NM_SNI_CAT_GAMING;
    if (domain_in_csv(ext->cfg.censored_domains, sni))
        return NM_SNI_CAT_CENSORED;
    return NM_SNI_CAT_UNCENSORED;
}

NM_STATUS nm_dpi_ext_feed_reasm(NM_DPI_EXT *ext, uint32_t flow_hash,
                                 uint8_t proto, const uint8_t *payload,
                                 uint32_t len, int is_first,
                                 uint8_t **out_buf, uint32_t *out_len)
{
    (void)flow_hash; (void)proto; (void)payload; (void)len; (void)is_first;
    if (!ext || !out_buf || !out_len) return NM_ERR_PARAM;
    *out_buf = NULL;
    *out_len = 0;
    return NM_ERR_DISABLED;
}

NM_STATUS nm_dpi_ext_split_for_anti_dpi(NM_DPI_EXT *ext,
                                          uint8_t *in_pkt, uint32_t in_len,
                                          uint8_t *out_seg2,
                                          uint32_t out_seg2_cap,
                                          uint32_t *out_seg1_len,
                                          uint32_t *out_seg2_len)
{
    (void)in_pkt; (void)in_len; (void)out_seg2; (void)out_seg2_cap;
    if (!ext || !out_seg1_len || !out_seg2_len) return NM_ERR_PARAM;
    *out_seg1_len = 0;
    *out_seg2_len = 0;
    return NM_ERR_DISABLED;
}
