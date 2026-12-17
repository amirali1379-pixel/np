#include <assert.h>
#include "../QOS-c/qos_engine/wqe_gamebubble_override.h"
#include "../np-c/windivert_np_gameflow.h"

int main(void)
{
    /* NP/GameBubble disabled: the legacy non-game veto remains unchanged. */
    assert(!WqeGameBubblePassesClassifierVeto(0, 1));
    /* No veto means the original endpoint/warmup heuristics still run; this
     * bridge does not turn an otherwise-unknown flow into a game. */
    assert(WqeGameBubblePassesClassifierVeto(0, 0));
    /* A positive NP identity wins the high-confidence non-game veto. */
    assert(WqeGameBubblePassesClassifierVeto(1, 1));
    assert(WqeGameBubblePassesClassifierVeto(1, 0));

    {
        const uint32_t fake_ip = 0x0A0000FEu;
        const uint32_t real_ip = 0xC0000201u;
        const uint32_t server_ip = 0xC633640Au;
        const uint32_t gateway_ip = 0xC0A86401u;
        WDNP_GAMEFLOW_TUPLE outbound = { real_ip, server_ip, 40000u, 27015u, 17u };
        WDNP_GAMEFLOW_TUPLE inbound = { server_ip, fake_ip, 27015u, 40000u, 17u };
        WDNP_GAMEFLOW_TUPLE pre_nat = { fake_ip, server_ip, 40000u, 27015u, 17u };
        WDNP_GAMEFLOW_TUPLE gateway = { gateway_ip, server_ip, 40000u, 27015u, 17u };

        WdnpGameFlowNormalizeTuple(&outbound, 1, fake_ip, real_ip);
        WdnpGameFlowNormalizeTuple(&inbound, 0, fake_ip, real_ip);
        WdnpGameFlowNormalizeTuple(&pre_nat, 1, fake_ip, real_ip);
        WdnpGameFlowNormalizeTuple(&gateway, 1, fake_ip, real_ip);
        assert(outbound.SrcIP == real_ip && outbound.SrcPort == 40000u);
        assert(inbound.SrcIP == outbound.SrcIP && inbound.DstIP == outbound.DstIP);
        assert(inbound.SrcPort == outbound.SrcPort && inbound.DstPort == outbound.DstPort);
        assert(pre_nat.SrcIP == real_ip);
        assert(gateway.SrcIP == gateway_ip); /* gateway-originated traffic is not aliased */
        assert(WdnpGameFlowHasExplicitGamePort(0, 1));
        assert(WdnpGameFlowHasExplicitGamePort(1, 0));
        assert(!WdnpGameFlowHasExplicitGamePort(0, 0));
    }
    return 0;
}
