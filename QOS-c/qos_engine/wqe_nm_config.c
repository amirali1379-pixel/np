/*
 * Generated-module configuration loader.
 *
 * All generated modules and packet transformations are forced OFF by a
 * hard safety gate after parsing. INI values cannot enable them. This file
 * only preserves validated defaults and configuration metadata until the
 * modules have real integrations and Windows packet-level validation.
 */

#include "wqe_nm_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include "nm_compat.h"
#endif

/* ------------------------------------------------------------------ */
/* Defaults                                                           */
/* ------------------------------------------------------------------ */

static const NM_CONFIG g_defaults = {
    /* NAT */
    { /* nat */
        0,        /* enabled — disabled until STUN mapping is corrected */
        60000,    /* probe_interval_ms */
        3000,     /* probe_timeout_ms */
        5000,     /* probe_jitter_ms */
        300000,   /* max_stale_ms */
        {{"stun.l.google.com",19302},{"stun1.l.google.com",19302},
         {"stun2.l.google.com",19302},{"",0}},
        0,        /* use_passive_only */
        1,        /* avoid_during_game */
    },
    /* DPI ext */
    { /* dpi_ext */
        0,        /* enabled — disabled until TCP reassembly is sequence-correct */
        0,        /* enable_reassembly */
        0,        /* enable_ja4 */
        0,        /* enable_sni_frag — unsafe packet rewrite disabled until reassembly/split is validated */
        1,        /* sni_frag_split_offset */
        1,        /* sni_frag_max_per_flow */
        "",       /* censored_domains */
        "",       /* gaming_domains */
        ".ir",    /* domestic_tld */
    },
    /* UDP reliability */
    { /* udp_reliability */
        0,        /* enabled */
        "",       /* enable_for_ports */
        200,      /* rto_min_ms */
        2000,     /* rto_max_ms */
        3,        /* fast_retransmit_dup_acks */
        1,        /* tlp_enable */
        200,      /* tlp_timeout_ms */
    },
    /* UDP multipath */
    { /* udp_multipath */
        0,        /* enabled */
        "",       /* enable_for_ports */
        1,        /* alt_line_id */
        2000000,  /* max_bps */
    },
    /* MTU activator */
    { /* mtu_activator */
        0,        /* enabled — probe packet construction is not production-safe */
        2000,     /* probe_interval_ms */
        3000,     /* probe_timeout_ms */
        1,        /* exclude_gaming_ports */
        1,        /* conservative_udp_ack */
        16,       /* max_probes_in_flight */
        1200,     /* start_mtu */
        1500,     /* max_mtu */
    },
    /* Sched ext */
    { /* sched_ext */
        0,        /* enabled — queue path is not integrated */
        0,        /* fastlane_game_udp */
        5,        /* latency_cap_ms */
        100,      /* watchdog_tick_hz */
        1024,     /* max_deadline_queue */
    },
    /* Route engine */
    { /* route_engine */
        0,        /* enabled — no live route selection integration */
        5000,     /* migration_cooldown_ms */
        50,       /* drain_settle_ms */
        5000,     /* health_probe_interval_ms */
        "1.1.1.1",/* health_probe_target */
        50000,    /* failover_loss_ppm */
        1000,     /* failover_rtt_ms */
        2,        /* max_lines */
    },
    /* Anti-censor */
    { /* anti_censor */
        0,        /* enabled (master switch, OFF by default) */
        0,        /* enable_tls_padding */
        0,        /* enable_host_obfuscate */
        0,        /* enable_dns_randomize */
        0,        /* enable_tfo_bit */
        0,        /* enable_handshake_delay */
        3000,     /* max_handshake_delay_us */
        16,       /* pad_tls_min_bytes */
        64,       /* pad_tls_max_bytes */
        2,        /* apply_to_categories (NM_SNI_CAT_CENSORED) */
    },
};

const NM_CONFIG *nm_config_defaults(void) {
    return &g_defaults;
}

/* ------------------------------------------------------------------ */
/* INI file path resolution                                           */
/* ------------------------------------------------------------------ */

#ifdef _WIN32

static int nm_read_ini_int(const char *file, const char *section,
                            const char *key, int def) {
    char path[MAX_PATH];
    (void)snprintf(path, sizeof(path), "%s", file);
    return (int)GetPrivateProfileIntA(section, key, def, path);
}

static int nm_read_ini_str(const char *file, const char *section,
                            const char *key, char *out, int out_sz,
                            const char *def) {
    char path[MAX_PATH];
    (void)snprintf(path, sizeof(path), "%s", file);
    return (int)GetPrivateProfileStringA(section, key, def, out, (DWORD)out_sz, path);
}

#else  /* Linux shim */

extern int nm_ini_get_int(const char *file, const char *section, const char *key, int def);
extern int nm_ini_get_str(const char *file, const char *section, const char *key,
                          char *out, int out_sz, const char *def);

static int nm_read_ini_int(const char *file, const char *section,
                            const char *key, int def) {
    return nm_ini_get_int(file, section, key, def);
}

static int nm_read_ini_str(const char *file, const char *section,
                            const char *key, char *out, int out_sz,
                            const char *def) {
    return nm_ini_get_str(file, section, key, out, out_sz, def);
}

#endif

/* ------------------------------------------------------------------ */
/* Stun server parsing ("host:port")                                  */
/* ------------------------------------------------------------------ */

static void parse_stun_server(const char *s, NM_STUN_SERVER *out) {
    const char *colon = strrchr(s, ':');
    if (!colon || colon == s) {
        strncpy(out->host, s, sizeof(out->host) - 1);
        out->host[sizeof(out->host) - 1] = 0;
        out->port = 19302;
        return;
    }
    size_t hlen = (size_t)(colon - s);
    if (hlen >= sizeof(out->host)) hlen = sizeof(out->host) - 1;
    memcpy(out->host, s, hlen);
    out->host[hlen] = 0;
    out->port = (uint16_t)atoi(colon + 1);
    if (out->port == 0) out->port = 19302;
}

/* ------------------------------------------------------------------ */
/* Main loader                                                        */
/* ------------------------------------------------------------------ */

NM_STATUS nm_config_load(const char *ini_path, NM_CONFIG *out) {
    if (!out) return NM_ERR_PARAM;
    *out = g_defaults;
    if (!ini_path) return NM_OK;   /* use defaults */

    /* NAT */
    out->nat.enabled              = nm_read_ini_int(ini_path, "NATAnalyzer", "Enabled", out->nat.enabled);
    out->nat.probe_interval_ms    = nm_read_ini_int(ini_path, "NATAnalyzer", "ProbeIntervalMs", out->nat.probe_interval_ms);
    out->nat.probe_timeout_ms     = nm_read_ini_int(ini_path, "NATAnalyzer", "ProbeTimeoutMs", out->nat.probe_timeout_ms);
    out->nat.probe_jitter_ms      = nm_read_ini_int(ini_path, "NATAnalyzer", "ProbeJitterMs", out->nat.probe_jitter_ms);
    out->nat.max_stale_ms         = nm_read_ini_int(ini_path, "NATAnalyzer", "MaxStaleMs", out->nat.max_stale_ms);
    out->nat.use_passive_only     = nm_read_ini_int(ini_path, "NATAnalyzer", "UsePassiveOnly", out->nat.use_passive_only);
    out->nat.avoid_during_game    = nm_read_ini_int(ini_path, "NATAnalyzer", "AvoidDuringGame", out->nat.avoid_during_game);

    {
        char buf[256];
        nm_read_ini_str(ini_path, "NATAnalyzer", "StunServer1", buf, sizeof(buf), "");
        if (buf[0]) parse_stun_server(buf, &out->nat.servers[0]);
        nm_read_ini_str(ini_path, "NATAnalyzer", "StunServer2", buf, sizeof(buf), "");
        if (buf[0]) parse_stun_server(buf, &out->nat.servers[1]);
        nm_read_ini_str(ini_path, "NATAnalyzer", "StunServer3", buf, sizeof(buf), "");
        if (buf[0]) parse_stun_server(buf, &out->nat.servers[2]);
    }

    /* DPI ext */
    out->dpi_ext.enabled             = nm_read_ini_int(ini_path, "DpiExt", "Enabled", out->dpi_ext.enabled);
    out->dpi_ext.enable_reassembly   = nm_read_ini_int(ini_path, "DpiExt", "EnableReassembly", out->dpi_ext.enable_reassembly);
    out->dpi_ext.enable_ja4          = nm_read_ini_int(ini_path, "DpiExt", "EnableJa4", out->dpi_ext.enable_ja4);
    out->dpi_ext.enable_sni_frag     = nm_read_ini_int(ini_path, "DpiExt", "EnableSniFrag", out->dpi_ext.enable_sni_frag);
    out->dpi_ext.sni_frag_split_offset = nm_read_ini_int(ini_path, "DpiExt", "SniFragSplitOffset", out->dpi_ext.sni_frag_split_offset);
    out->dpi_ext.sni_frag_max_per_flow = nm_read_ini_int(ini_path, "DpiExt", "SniFragMaxPerFlow", out->dpi_ext.sni_frag_max_per_flow);
    nm_read_ini_str(ini_path, "DpiExt", "CensoredDomains", out->dpi_ext.censored_domains,
                     sizeof(out->dpi_ext.censored_domains), "");
    nm_read_ini_str(ini_path, "DpiExt", "GamingDomains", out->dpi_ext.gaming_domains,
                     sizeof(out->dpi_ext.gaming_domains), "");
    nm_read_ini_str(ini_path, "DpiExt", "DomesticTld", out->dpi_ext.domestic_tld,
                     sizeof(out->dpi_ext.domestic_tld), ".ir");

    /* UDP reliability */
    out->udp_reliability.enabled       = nm_read_ini_int(ini_path, "UdpReliability", "Enabled", out->udp_reliability.enabled);
    nm_read_ini_str(ini_path, "UdpReliability", "EnableForPorts", out->udp_reliability.enable_for_ports,
                     sizeof(out->udp_reliability.enable_for_ports), "");
    out->udp_reliability.rto_min_ms    = nm_read_ini_int(ini_path, "UdpReliability", "RtoMinMs", out->udp_reliability.rto_min_ms);
    out->udp_reliability.rto_max_ms    = nm_read_ini_int(ini_path, "UdpReliability", "RtoMaxMs", out->udp_reliability.rto_max_ms);
    out->udp_reliability.fast_retransmit_dup_acks = nm_read_ini_int(ini_path, "UdpReliability", "FastRetransmitDupAcks", out->udp_reliability.fast_retransmit_dup_acks);
    out->udp_reliability.tlp_enable    = nm_read_ini_int(ini_path, "UdpReliability", "TlpEnable", out->udp_reliability.tlp_enable);
    out->udp_reliability.tlp_timeout_ms = nm_read_ini_int(ini_path, "UdpReliability", "TlpTimeoutMs", out->udp_reliability.tlp_timeout_ms);

    /* UDP multipath */
    out->udp_multipath.enabled = nm_read_ini_int(ini_path, "UdpMultipath", "Enabled", out->udp_multipath.enabled);
    nm_read_ini_str(ini_path, "UdpMultipath", "EnableForPorts", out->udp_multipath.enable_for_ports,
                     sizeof(out->udp_multipath.enable_for_ports), "");
    out->udp_multipath.alt_line_id = nm_read_ini_int(ini_path, "UdpMultipath", "AltLineId", out->udp_multipath.alt_line_id);
    out->udp_multipath.max_bps     = (uint32_t)nm_read_ini_int(ini_path, "UdpMultipath", "MaxBps", (int)out->udp_multipath.max_bps);

    /* MTU activator */
    out->mtu_activator.enabled              = nm_read_ini_int(ini_path, "MtuActivator", "Enabled", out->mtu_activator.enabled);
    out->mtu_activator.probe_interval_ms    = nm_read_ini_int(ini_path, "MtuActivator", "ProbeIntervalMs", out->mtu_activator.probe_interval_ms);
    out->mtu_activator.probe_timeout_ms     = nm_read_ini_int(ini_path, "MtuActivator", "ProbeTimeoutMs", out->mtu_activator.probe_timeout_ms);
    out->mtu_activator.exclude_gaming_ports = nm_read_ini_int(ini_path, "MtuActivator", "ExcludeGamingPorts", out->mtu_activator.exclude_gaming_ports);
    out->mtu_activator.conservative_udp_ack = nm_read_ini_int(ini_path, "MtuActivator", "ConservativeUdpAck", out->mtu_activator.conservative_udp_ack);
    out->mtu_activator.max_probes_in_flight = nm_read_ini_int(ini_path, "MtuActivator", "MaxProbesInFlight", out->mtu_activator.max_probes_in_flight);
    out->mtu_activator.start_mtu            = (uint16_t)nm_read_ini_int(ini_path, "MtuActivator", "StartMtu", out->mtu_activator.start_mtu);
    out->mtu_activator.max_mtu              = (uint16_t)nm_read_ini_int(ini_path, "MtuActivator", "MaxMtu", out->mtu_activator.max_mtu);

    /* Sched ext */
    out->sched_ext.enabled            = nm_read_ini_int(ini_path, "SchedExt", "Enabled", out->sched_ext.enabled);
    out->sched_ext.fastlane_game_udp  = nm_read_ini_int(ini_path, "SchedExt", "FastlaneGameUdp", out->sched_ext.fastlane_game_udp);
    out->sched_ext.latency_cap_ms     = nm_read_ini_int(ini_path, "SchedExt", "LatencyCapMs", out->sched_ext.latency_cap_ms);
    out->sched_ext.watchdog_tick_hz   = nm_read_ini_int(ini_path, "SchedExt", "WatchdogTickHz", out->sched_ext.watchdog_tick_hz);
    out->sched_ext.max_deadline_queue = (uint32_t)nm_read_ini_int(ini_path, "SchedExt", "MaxDeadlineQueue", (int)out->sched_ext.max_deadline_queue);

    /* Route engine */
    out->route_engine.enabled                = nm_read_ini_int(ini_path, "RouteEngine", "Enabled", out->route_engine.enabled);
    out->route_engine.migration_cooldown_ms  = nm_read_ini_int(ini_path, "RouteEngine", "MigrationCooldownMs", out->route_engine.migration_cooldown_ms);
    out->route_engine.drain_settle_ms        = nm_read_ini_int(ini_path, "RouteEngine", "DrainSettleMs", out->route_engine.drain_settle_ms);
    out->route_engine.health_probe_interval_ms = nm_read_ini_int(ini_path, "RouteEngine", "HealthProbeIntervalMs", out->route_engine.health_probe_interval_ms);
    nm_read_ini_str(ini_path, "RouteEngine", "HealthProbeTarget", out->route_engine.health_probe_target,
                     sizeof(out->route_engine.health_probe_target), "1.1.1.1");
    out->route_engine.failover_loss_ppm = (uint32_t)nm_read_ini_int(ini_path, "RouteEngine", "FailoverLossPpm", (int)out->route_engine.failover_loss_ppm);
    out->route_engine.failover_rtt_ms   = nm_read_ini_int(ini_path, "RouteEngine", "FailoverRttMs", out->route_engine.failover_rtt_ms);
    out->route_engine.max_lines         = nm_read_ini_int(ini_path, "RouteEngine", "MaxLines", out->route_engine.max_lines);
    if (out->route_engine.max_lines > NM_NAT_MAX_LINES)
        out->route_engine.max_lines = NM_NAT_MAX_LINES;

    /* Anti-censor */
    out->anti_censor.enabled                = nm_read_ini_int(ini_path, "AntiCensor", "Enabled", out->anti_censor.enabled);
    out->anti_censor.enable_tls_padding     = nm_read_ini_int(ini_path, "AntiCensor", "EnableTlsPadding", out->anti_censor.enable_tls_padding);
    out->anti_censor.enable_host_obfuscate  = nm_read_ini_int(ini_path, "AntiCensor", "EnableHostObfuscate", out->anti_censor.enable_host_obfuscate);
    out->anti_censor.enable_dns_randomize   = nm_read_ini_int(ini_path, "AntiCensor", "EnableDnsRandomize", out->anti_censor.enable_dns_randomize);
    out->anti_censor.enable_tfo_bit         = nm_read_ini_int(ini_path, "AntiCensor", "EnableTfoBit", out->anti_censor.enable_tfo_bit);
    out->anti_censor.enable_handshake_delay = nm_read_ini_int(ini_path, "AntiCensor", "EnableHandshakeDelay", out->anti_censor.enable_handshake_delay);
    out->anti_censor.max_handshake_delay_us = (uint32_t)nm_read_ini_int(ini_path, "AntiCensor", "MaxHandshakeDelayUs", (int)out->anti_censor.max_handshake_delay_us);
    out->anti_censor.pad_tls_min_bytes      = (uint16_t)nm_read_ini_int(ini_path, "AntiCensor", "PadTlsMinBytes", out->anti_censor.pad_tls_min_bytes);
    out->anti_censor.pad_tls_max_bytes      = (uint16_t)nm_read_ini_int(ini_path, "AntiCensor", "PadTlsMaxBytes", out->anti_censor.pad_tls_max_bytes);
    out->anti_censor.apply_to_categories    = (uint8_t)nm_read_ini_int(ini_path, "AntiCensor", "ApplyToCategories", out->anti_censor.apply_to_categories);

    /*
     * SAFETY GATE — generated modules are not production-ready yet.
     * Keep every module inert even if an INI file requests Enabled=1.
     * This is intentional until the implementations are reconciled with
     * the real NP/WQE APIs and pass the Windows x64 build + packet tests.
     * Do not remove this gate as part of routine config changes.
     */
    out->nat.enabled = 0;
    out->dpi_ext.enabled = 0;
    out->dpi_ext.enable_reassembly = 0;
    out->dpi_ext.enable_ja4 = 0;
    out->dpi_ext.enable_sni_frag = 0;
    out->udp_reliability.enabled = 0;
    out->udp_multipath.enabled = 0;
    out->mtu_activator.enabled = 0;
    out->sched_ext.enabled = 0;
    out->sched_ext.fastlane_game_udp = 0;
    out->route_engine.enabled = 0;
    out->anti_censor.enabled = 0;
    out->anti_censor.enable_tls_padding = 0;
    out->anti_censor.enable_host_obfuscate = 0;
    out->anti_censor.enable_dns_randomize = 0;
    out->anti_censor.enable_tfo_bit = 0;
    out->anti_censor.enable_handshake_delay = 0;

    /* Validation */
    if (out->nat.probe_interval_ms < 1000) out->nat.probe_interval_ms = 1000;
    if (out->nat.probe_timeout_ms < 250) out->nat.probe_timeout_ms = 250;
    if (out->nat.probe_timeout_ms > 5000) out->nat.probe_timeout_ms = 5000;
    if (out->mtu_activator.start_mtu < 576) out->mtu_activator.start_mtu = 576;
    if (out->mtu_activator.max_mtu > 9000)  out->mtu_activator.max_mtu = 9000;
    if (out->mtu_activator.max_mtu < out->mtu_activator.start_mtu)
        out->mtu_activator.max_mtu = out->mtu_activator.start_mtu;
    if (out->sched_ext.latency_cap_ms < 1) out->sched_ext.latency_cap_ms = 1;
    if (out->sched_ext.latency_cap_ms > 50) out->sched_ext.latency_cap_ms = 50;
    if (out->anti_censor.max_handshake_delay_us > 5000)
        out->anti_censor.max_handshake_delay_us = 5000;  /* hard cap below 5ms anti-cheat threshold */

    return NM_OK;
}
