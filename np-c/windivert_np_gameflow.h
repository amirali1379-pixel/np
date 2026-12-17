#ifndef WDNP_GAMEFLOW_H
#define WDNP_GAMEFLOW_H

#include <stdint.h>

typedef struct _WDNP_GAMEFLOW_TUPLE {
    uint32_t SrcIP;
    uint32_t DstIP;
    uint16_t SrcPort;
    uint16_t DstPort;
    uint8_t Protocol;
} WDNP_GAMEFLOW_TUPLE;

/* Family-aware tuple API. Address words use the same representation as
 * WDNP_FLOW_KEY: IPv4 occupies word 0; IPv6 occupies all four words. The
 * legacy IPv4-only WDNP_GAMEFLOW_TUPLE above remains source/ABI compatible. */
typedef struct _WDNP_GAMEFLOW_TUPLE_V2 {
    uint32_t SrcIP[4];
    uint32_t DstIP[4];
    uint16_t SrcPort;
    uint16_t DstPort;
    uint8_t Protocol;
    uint8_t Family; /* 4 or 6 */
} WDNP_GAMEFLOW_TUPLE_V2;

/* Normalize both directions to client -> server. NAT translation is
 * deliberately restricted to IPv4; IPv6 addresses are never truncated. */
static inline int WdnpGameFlowNormalizeTupleV2(WDNP_GAMEFLOW_TUPLE_V2 *tuple,
                                                int outbound,
                                                uint32_t fake_ipv4,
                                                uint32_t real_ipv4)
{
    uint32_t i;
    if (!tuple || (tuple->Family != 4u && tuple->Family != 6u)) return 0;
    if (!outbound) {
        for (i = 0; i < 4u; ++i) {
            uint32_t ip = tuple->SrcIP[i];
            tuple->SrcIP[i] = tuple->DstIP[i];
            tuple->DstIP[i] = ip;
        }
        {
            uint16_t port = tuple->SrcPort;
            tuple->SrcPort = tuple->DstPort;
            tuple->DstPort = port;
        }
    }
    if (tuple->Family == 4u && fake_ipv4 != 0u && real_ipv4 != 0u &&
        tuple->SrcIP[0] == fake_ipv4)
        tuple->SrcIP[0] = real_ipv4;
    return 1;
}

/* Normalize both packet directions to client -> server. The Relay NAT mapping
 * is applied only to the canonical source when it equals FakeIP. */
static inline void WdnpGameFlowNormalizeTuple(WDNP_GAMEFLOW_TUPLE *tuple,
                                               int outbound,
                                               uint32_t fake_ip,
                                               uint32_t real_ip)
{
    if (!tuple) return;
    if (!outbound) {
        uint32_t ip = tuple->SrcIP;
        uint16_t port = tuple->SrcPort;
        tuple->SrcIP = tuple->DstIP;
        tuple->DstIP = ip;
        tuple->SrcPort = tuple->DstPort;
        tuple->DstPort = port;
    }
    if (fake_ip != 0u && real_ip != 0u && tuple->SrcIP == fake_ip)
        tuple->SrcIP = real_ip;
}

static inline int WdnpGameFlowHasExplicitGamePort(int source_is_game,
                                                   int destination_is_game)
{
    return source_is_game || destination_is_game;
}

#endif
