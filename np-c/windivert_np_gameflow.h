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
