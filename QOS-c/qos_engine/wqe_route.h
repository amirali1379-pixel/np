/*
 * Route engine adapter.
 *
 * FIX: previously this was a metrics-only stub ("does not select or
 * change an interface"). We now actually call WqeLineSelect() inside
 * nm_route_apply_decision() so multi-WAN selection works when the
 * engine is enabled in config. The egress decision still returns
 * to the caller (Relay) which is responsible for using the returned
 * ifidx in WinDivertSend; this module never touches a WinDivert
 * handle directly.
 *
 * Observation adapters (observe_packet / observe_loss) feed RTT,
 * byte, and loss samples into the existing WQE line manager.
 *
 * The engine is gated by the `enabled` flag in [RouteEngine] of
 * anti_censor.ini and is a no-op when disabled.
 */

#ifndef NM_ROUTE_ENGINE_H
#define NM_ROUTE_ENGINE_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_ROUTE_MAX_LINES 4

typedef struct NM_ROUTE_ENGINE NM_ROUTE_ENGINE;

NM_STATUS nm_route_engine_init(NM_ROUTE_ENGINE **out, const char *config_path);
void nm_route_engine_shutdown(NM_ROUTE_ENGINE *eng);

NM_STATUS nm_route_register_line(NM_ROUTE_ENGINE *eng,
                                  uint32_t line_id, uint32_t ifidx,
                                  const char *name, uint32_t priority);

/* Optional observation adapters; they never alter or delay packets. */
NM_STATUS nm_route_engine_observe_packet(NM_ROUTE_ENGINE *eng,
                                          uint32_t flow_hash,
                                          uint32_t line_id,
                                          uint32_t bytes,
                                          uint32_t rtt_ms,
                                          int is_outbound);
NM_STATUS nm_route_engine_observe_loss(NM_ROUTE_ENGINE *eng,
                                        uint32_t line_id,
                                        uint32_t loss_ppm);

/*
 * FIX: now actually calls WqeLineSelect() and returns the chosen
 * line's ifidx in *out_ifidx. Returns NM_ERR_DISABLED when the engine
 * is disabled in config, NM_ERR_NOT_FOUND when no line is registered
 * or the manager is unavailable. On success the caller should use the
 * returned ifidx in WinDivertSend's addr->Network.IfIdx.
 */
NM_STATUS nm_route_apply_decision(NM_ROUTE_ENGINE *eng,
                                   uint32_t chosen_line_id,
                                   uint32_t flow_hash,
                                   uint32_t *out_ifidx);

/* No queue ownership is taken; compatibility API only. */
NM_STATUS nm_route_drain_pending(NM_ROUTE_ENGINE *eng,
                                  uint32_t flow_hash,
                                  uint32_t old_line_id);

void nm_route_engine_tick(NM_ROUTE_ENGINE *eng, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* NM_ROUTE_ENGINE_H */
