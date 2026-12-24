#ifndef __WINDIVERT_NP_GAMEBUBBLE_TRACE_H
#define __WINDIVERT_NP_GAMEBUBBLE_TRACE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _WDNP_GB_TRACE WDNP_GB_TRACE;

/* Capture-only telemetry. These calls never inspect packet payload bytes. */
WDNP_GB_TRACE *WdnpGbTraceStart(const WDNP_CFG_GAME_BUBBLE *cfg);
VOID WdnpGbTraceStop(WDNP_GB_TRACE *trace);
VOID WdnpGbTraceRecord(WDNP_GB_TRACE *trace,
                       const WDNP_FLOW_KEY *key,
                       UINT8 direction, UINT32 packet_size,
                       UINT64 monotonic_timestamp_us);
/* Async sidecar row: baseline deadline produced by the real selected Logic
 * after processing this packet. Flow ID uses the same per-session anonymizer. */
VOID WdnpGbTraceRecordBaseline(WDNP_GB_TRACE *trace,
                               const WDNP_FLOW_KEY *key,
                               UINT8 direction, UINT32 logic,
                               UINT64 monotonic_timestamp_us,
                               UINT64 baseline_deadline_us);
VOID WdnpGbTraceGetBaselineStats(const WDNP_GB_TRACE *trace,
                                 UINT64 *records_written,
                                 UINT64 *records_dropped,
                                 UINT64 *file_bytes);
VOID WdnpGbTraceGetStats(const WDNP_GB_TRACE *trace,
                         BOOL *enabled, UINT64 *records_written,
                         UINT64 *records_dropped, UINT64 *file_bytes);
BOOL WdnpGbTraceGetPath(const WDNP_GB_TRACE *trace, WCHAR *path, UINT path_chars);
BOOL WdnpGbTraceGetDirectory(const WDNP_GB_TRACE *trace, WCHAR *directory, UINT directory_chars);
DWORD WdnpGbTraceGetLastWriteError(const WDNP_GB_TRACE *trace);
DWORD WdnpGbTraceGetStartError(VOID);
VOID WdnpGbTraceGetStartDiagnostic(char *stage, UINT stage_chars,
                                   WCHAR *directory, UINT directory_chars);

#ifdef __cplusplus
}
#endif
#endif
