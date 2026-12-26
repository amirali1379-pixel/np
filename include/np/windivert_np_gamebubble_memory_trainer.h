#ifndef WDNP_GAMEBUBBLE_MEMORY_TRAINER_H
#define WDNP_GAMEBUBBLE_MEMORY_TRAINER_H

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _WDNP_GBM_TRAINER_CONFIG {
    uint32_t GapSplitUs;
    uint32_t MinBursts;
    uint32_t MinSessions;
    uint32_t MaxCvPermille;
    uint32_t DecayPermille;
} WDNP_GBM_TRAINER_CONFIG;

typedef struct _WDNP_GBM_TRAINER_RESULT {
    uint32_t TraceFiles;
    uint32_t ValidTraceFiles;
    uint32_t RejectedTraceFiles;
    uint64_t RecordsRead;
    uint64_t RecordsDropped;
    uint32_t NodesWritten;
    uint32_t EligibleNodes;
    DWORD Win32Error;
    char Stage[64];
    char Reason[96];
} WDNP_GBM_TRAINER_RESULT;

/* Native GBTR reader/validator. It never modifies or deletes its input. */
BOOL WdnpGbMemoryTrainerValidateTrace(
    const WCHAR *path, uint32_t gap_split_us,
    uint64_t *records_read, uint64_t *records_dropped,
    DWORD *error);

/* active_trace_path is the current writer-owned file and is never read. */
BOOL WdnpGbMemoryTrainerBuildCandidateEx(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, const WCHAR *active_trace_path,
    WDNP_GBM_TRAINER_RESULT *result);

/* Compatibility entry point for callers without a live writer. */
BOOL WdnpGbMemoryTrainerBuildCandidate(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, WDNP_GBM_TRAINER_RESULT *result);

#ifdef __cplusplus
}
#endif
#endif
