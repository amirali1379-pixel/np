/*
 * nm_config.h — Configuration structures for new_modules.
 */

#ifndef NM_CONFIG_H
#define NM_CONFIG_H

#include "wqe_nm_common.h"
#include "wqe_nat.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_MAX_STUN_SERVERS  4

typedef struct {
    char     host[128];
    uint16_t port;
} NM_STUN_SERVER;

typedef struct {
    int      enabled;
    int      probe_interval_ms;
    int      probe_timeout_ms;
    int      probe_jitter_ms;
    int      max_stale_ms;
    NM_STUN_SERVER servers[NM_MAX_STUN_SERVERS];
    int      use_passive_only;
    int      avoid_during_game;
} NM_NAT_CONFIG;

typedef struct {
    int      enabled;
    int      enable_reassembly;
    int      enable_ja4;
    int      enable_sni_frag;
    int      sni_frag_split_offset;
    int      sni_frag_max_per_flow;
    char     censored_domains[1024];
    char     gaming_domains[1024];
    char     domestic_tld[16];
} NM_DPI_EXT_CONFIG;

typedef struct {
    int      enabled;
    char     enable_for_ports[256];
    int      rto_min_ms;
    int      rto_max_ms;
    int      fast_retransmit_dup_acks;
    int      tlp_enable;
    int      tlp_timeout_ms;
} NM_UDP_RELIABILITY_CONFIG;

typedef struct {
    int      enabled;
    char     enable_for_ports[256];
    int      alt_line_id;
    uint32_t max_bps;
} NM_UDP_MULTIPATH_CONFIG;

typedef struct {
    int      enabled;
    int      probe_interval_ms;
    int      probe_timeout_ms;
    int      exclude_gaming_ports;
    int      conservative_udp_ack;
    int      max_probes_in_flight;
    uint16_t start_mtu;
    uint16_t max_mtu;
} NM_MTU_ACTIVATOR_CONFIG;

typedef struct {
    int      enabled;
    int      fastlane_game_udp;
    int      latency_cap_ms;
    int      watchdog_tick_hz;
    uint32_t max_deadline_queue;
} NM_SCHED_EXT_CONFIG;

typedef struct {
    int      enabled;
    int      migration_cooldown_ms;
    int      drain_settle_ms;
    int      health_probe_interval_ms;
    char     health_probe_target[64];
    uint32_t failover_loss_ppm;
    int      failover_rtt_ms;
    int      max_lines;
} NM_ROUTE_ENGINE_CONFIG;

typedef struct {
    int      enabled;             /* master switch */
    int      enable_tls_padding;
    int      enable_host_obfuscate;
    int      enable_dns_randomize;
    int      enable_tfo_bit;
    int      enable_handshake_delay;
    uint32_t max_handshake_delay_us;
    uint16_t pad_tls_min_bytes;
    uint16_t pad_tls_max_bytes;
    uint8_t  apply_to_categories;  /* bitmask of NM_SNI_CATEGORY */
} NM_ANTI_CENSOR_CONFIG;

typedef struct {
    NM_NAT_CONFIG          nat;
    NM_DPI_EXT_CONFIG      dpi_ext;
    NM_UDP_RELIABILITY_CONFIG udp_reliability;
    NM_UDP_MULTIPATH_CONFIG   udp_multipath;
    NM_MTU_ACTIVATOR_CONFIG   mtu_activator;
    NM_SCHED_EXT_CONFIG       sched_ext;
    NM_ROUTE_ENGINE_CONFIG    route_engine;
    NM_ANTI_CENSOR_CONFIG     anti_censor;
} NM_CONFIG;

const NM_CONFIG *nm_config_defaults(void);
NM_STATUS nm_config_load(const char *ini_path, NM_CONFIG *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_CONFIG_H */
