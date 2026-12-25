#ifndef TESTS_PORTABLE_WIN32_STUBS_NP_CORE_H
#define TESTS_PORTABLE_WIN32_STUBS_NP_CORE_H

#include "windivert_np_config.h"
#include "windivert_np_rtt.h"

/* Minimal owning core used only by the serial, metadata-only test fixture.
 * The production predictor translation unit itself is compiled unchanged. */
typedef struct WDNP_CORE {
    WDNP_CONFIG Cfg;
    WDNP_RTT_TRACKER Rtt;
    volatile LONG64 GamePacketsTx;
    volatile LONG64 GamePacketsRx;
    volatile LONG64 GameBytesTx;
    volatile LONG64 GameBytesRx;
    volatile LONG64 GameTxIntervalSumUs;
    volatile LONG64 GameRxIntervalSumUs;
    volatile LONG64 GameTxIntervalSamples;
    volatile LONG64 GameRxIntervalSamples;
    volatile LONG64 GameTxIntervalMaxUs;
    volatile LONG64 GameRxIntervalMaxUs;
    volatile LONG64 GameTxIntervalEwmaUs;
    volatile LONG64 GameRxIntervalEwmaUs;
    volatile LONG64 GameTxJitterEwmaUs;
    volatile LONG64 GameRxJitterEwmaUs;
} WDNP_CORE;

BOOL WdnpFlowIsGamePort(const WDNP_CONFIG *cfg, UINT16 port);

#endif
