#define UNICODE
#include <winsock2.h>
#include <windows.h>
#include <string.h>
#include "windivert_np_gamebubble.h"
#include "windivert_np_core.h"
#include "windivert_np_rtt.h"

VOID WdnpGameBubbleOnPacket(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
    const WDNP_FLOW_KEY *key, const WDNP_FLOW_KEY *rtt_key,
    UINT8 dir, UINT32 pkt_len, UINT64 now_us);

VOID WdnpZero(PVOID p, SIZE_T n) { memset(p, 0, n); }
UINT64 WdnpNowMs(VOID) { return 1; }
UINT64 WdnpNowUs(VOID) { return 1; }
UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *key) {
    const unsigned char *p = (const unsigned char *)key;
    UINT32 h = 2166136261u;
    SIZE_T i;
    for (i = 0; i < sizeof(*key); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}
BOOL WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}
BOOL WdnpRttGet(WDNP_RTT_TRACKER *tracker, const WDNP_FLOW_KEY *key,
                WDNP_RTT_ENTRY *out) {
    (void)tracker; (void)key; (void)out;
    return FALSE;
}

/* This first-stage probe verifies that the production GameBubble TU can be
 * linked into a Windows test executable. The differential driver is added
 * only after this link boundary is proven. */
int main(void) {
    void (*volatile production_entry)(WDNP_GAMEBUBBLE *, WDNP_CORE *,
        const WDNP_FLOW_KEY *, const WDNP_FLOW_KEY *, UINT8, UINT32, UINT64) =
        WdnpGameBubbleOnPacket;
    return production_entry == NULL ? 1 : 0;
}
