/*
 * Generated MTU activator — intentionally inert.
 *
 * The original probe builder extended cached IPv4 packets with zero bytes.
 * That does not create a valid protocol-aware PLPMTUD probe: UDP length,
 * TCP sequence/ACK correlation, and ICMP feedback were not handled safely.
 * The production NP PLPMTUD and MTU manager remain the only MTU authorities.
 *
 * This compatibility module preserves its exported API but never creates,
 * modifies, or injects packets. get_mss() returns the caller's existing
 * fallback until a correct adapter to the real NP APIs is implemented and
 * verified with packet-level tests.
 */

#include "wqe_nm_common.h"
#include "../../include/np/windivert_np_mtu_activator.h"
#include "wqe_nm_config.h"

#ifndef _WIN32
#include "nm_stubs.h"   /* فقط برای تست Linux — در ویندوز از هدرهای واقعی پروژه استفاده می‌شود */
#endif
#include <stdlib.h>
#include <string.h>

struct NM_MTU_ACTIVATOR {
    NM_MTU_ACTIVATOR_CONFIG cfg;
    CRITICAL_SECTION        lock;
};

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

NM_STATUS nm_mtu_activator_init(NM_MTU_ACTIVATOR **out, const char *config_path) {
    if (!out) return NM_ERR_PARAM;
    NM_MTU_ACTIVATOR *act = (NM_MTU_ACTIVATOR *)calloc(1, sizeof(*act));
    if (!act) return NM_ERR_NOMEM;
    InitializeCriticalSection(&act->lock);

    NM_CONFIG full;
    if (nm_config_load(config_path, &full) == NM_OK) {
        act->cfg = full.mtu_activator;
    }
    *out = act;
    return NM_OK;
}

void nm_mtu_activator_shutdown(NM_MTU_ACTIVATOR *act) {
    if (!act) return;
    DeleteCriticalSection(&act->lock);
    free(act);
}

/* ------------------------------------------------------------------ */
/* Outbound observation                                               */
/* ------------------------------------------------------------------ */

NM_STATUS nm_mtu_activator_on_send(NM_MTU_ACTIVATOR *act,
                                    uint32_t dst_ip, uint32_t pkt_size,
                                    uint32_t seq, int is_tcp) {
    (void)act; (void)dst_ip; (void)pkt_size; (void)seq; (void)is_tcp;
    return NM_ERR_DISABLED;
}

/*
 * Extended hook (not in header) — Relay calls this alongside on_send
 * to feed the raw outbound packet so the tick path can build probe
 * packets from it. Without this, tick returns 0 probe descriptors.
 */
NM_STATUS nm_mtu_activator_cache_outbound(NM_MTU_ACTIVATOR *act,
                                            uint32_t dst_ip,
                                            const uint8_t *raw, uint32_t len) {
    (void)act; (void)dst_ip; (void)raw; (void)len;
    return NM_ERR_DISABLED;
}

/* ------------------------------------------------------------------ */
/* Inbound observation                                                */
/* ------------------------------------------------------------------ */

NM_STATUS nm_mtu_activator_on_ack(NM_MTU_ACTIVATOR *act,
                                   uint32_t src_ip, uint32_t ack_seq,
                                   int is_tcp) {
    (void)act; (void)src_ip; (void)ack_seq; (void)is_tcp;
    return NM_ERR_DISABLED;
}

/* ------------------------------------------------------------------ */
/* MSS query                                                          */
/* ------------------------------------------------------------------ */

uint16_t nm_mtu_activator_get_mss(NM_MTU_ACTIVATOR *act,
                                   uint32_t dst_ip, uint16_t dst_port,
                                   uint16_t fallback) {
    (void)act; (void)dst_ip; (void)dst_port;
    return fallback;
}

/* ------------------------------------------------------------------ */
/* Tick — schedule probes, time out lost probes, build descriptors    */
/* ------------------------------------------------------------------ */

NM_STATUS nm_mtu_activator_tick(NM_MTU_ACTIVATOR *act, uint64_t now_ms,
                                 NM_MTU_PROBE_DESC *out_descs,
                                 uint32_t max_descs,
                                 uint32_t *out_count) {
    (void)now_ms; (void)out_descs; (void)max_descs;
    if (!act || !out_count) return NM_ERR_PARAM;
    *out_count = 0;
    return NM_ERR_DISABLED;
}

/* ------------------------------------------------------------------ */
/* Black-hole signaling                                               */
/* ------------------------------------------------------------------ */

NM_STATUS nm_mtu_activator_mark_blackhole(NM_MTU_ACTIVATOR *act,
                                           uint32_t dst_ip) {
    (void)act; (void)dst_ip;
    return NM_ERR_DISABLED;
}