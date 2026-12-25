#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "windivert_np_gamebubble_memory.h"

#define GBM_TEST_GAP_SPLIT_US 200000u
#define GBM_TEST_MIN_BURSTS 5u
#define GBM_TEST_MIN_SESSIONS 2u
#define GBM_TEST_MAX_CV_PERMILLE 500u
#define GBM_TEST_PROTOCOL 17u
#define GBM_TEST_PACKET_SIZE 100u
#define GBM_TEST_WORKERS 4u
#define GBM_TEST_ITERATIONS 2000u

#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, message); \
            return 1; \
        } \
    } while (0)

typedef struct _GBM_WORKER_CONTEXT {
    WDNP_GB_MEMORY *Memory;
    UINT32 WorkerId;
} GBM_WORKER_CONTEXT;

static BOOL set_future_write_time(const char *path, DWORD seconds)
{
    HANDLE file;
    FILETIME write_time;
    ULARGE_INTEGER value;
    BOOL ok;

    file = CreateFileA(path, FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;

    GetSystemTimeAsFileTime(&write_time);
    value.LowPart = write_time.dwLowDateTime;
    value.HighPart = write_time.dwHighDateTime;
    value.QuadPart += (ULONGLONG)seconds * 10000000ULL;
    write_time.dwLowDateTime = value.LowPart;
    write_time.dwHighDateTime = value.HighPart;
    ok = SetFileTime(file, NULL, NULL, &write_time);
    CloseHandle(file);
    return ok;
}

static BOOL replace_file_atomically(const char *source, const char *destination,
                                    DWORD future_seconds)
{
    char temporary[MAX_PATH];

    if (sprintf_s(temporary, MAX_PATH, "%s.swap", destination) < 0)
        return FALSE;
    DeleteFileA(temporary);
    if (!CopyFileA(source, temporary, FALSE)) return FALSE;
    if (!set_future_write_time(temporary, future_seconds)) {
        DeleteFileA(temporary);
        return FALSE;
    }
    if (!MoveFileExA(temporary, destination,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(temporary);
        return FALSE;
    }
    return TRUE;
}

static BOOL wait_for_generation(WDNP_GB_MEMORY *memory, UINT32 previous,
                                DWORD timeout_ms)
{
    DWORD elapsed = 0;
    while (elapsed < timeout_ms) {
        if (WdnpGbMemoryGeneration(memory) != previous) return TRUE;
        Sleep(100);
        elapsed += 100;
    }
    return FALSE;
}

static DWORD WINAPI memory_worker(LPVOID parameter)
{
    GBM_WORKER_CONTEXT *context = (GBM_WORKER_CONTEXT *)parameter;
    WDNP_GB_MEMORY_FLOW flow;
    UINT32 i;

    ZeroMemory(&flow, sizeof(flow));
    for (i = 0; i < GBM_TEST_ITERATIONS; ++i) {
        UINT64 timestamp = 1000000ULL +
            (UINT64)context->WorkerId * 10000000ULL +
            (UINT64)i * 1000ULL;
        WdnpGbMemoryObserve(context->Memory, &flow, 0u,
            GBM_TEST_PROTOCOL, GBM_TEST_PACKET_SIZE, timestamp, 1u);
        (void)WdnpGbMemoryApplyDeadline(context->Memory, &flow, 0u, 1u,
            2u, TRUE, TRUE, TRUE, FALSE, 8u, timestamp,
            timestamp + 5000ULL);
    }
    return 0;
}

int main(int argc, char **argv)
{
    WDNP_GB_MEMORY *memory = NULL;
    WDNP_GB_MEMORY *empty_memory = NULL;
    WDNP_GB_MEMORY *training_memory = NULL;
    WDNP_GB_MEMORY_FLOW flow;
    WDNP_GB_MEMORY_FLOW inbound_flow;
    UINT32 generation1, generation2;
    UINT64 incumbent = 1005000ULL;
    UINT64 predicted;
    UINT64 result;
    char missing_path[MAX_PATH];
    char *stats = NULL;
    char diagnostic_path[MAX_PATH], diagnostic_result[32], diagnostic_stage[96];
    char training_database[MAX_PATH];
    WCHAR builder_path[MAX_PATH], training_directory[MAX_PATH];
    WCHAR training_trace[MAX_PATH], retry_trace[MAX_PATH], junk_log[MAX_PATH];
    UINT32 diagnostic_error, diagnostic_nodes, diagnostic_eligible;
    HANDLE threads[GBM_TEST_WORKERS];
    GBM_WORKER_CONTEXT contexts[GBM_TEST_WORKERS];
    UINT32 i;
    DWORD wait_result;

    CHECK(argc == 6,
        "expected valid-a.gbpm valid-b.gbpm corrupt.gbpm builder.py trace-directory");

    CHECK(sprintf_s(missing_path, MAX_PATH, "%s.disabled", argv[1]) >= 0,
        "disabled-mode database path construction failed");
    DeleteFileA(missing_path);
    empty_memory = WdnpGbMemoryStart(missing_path, 0u, 0u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE);
    CHECK(empty_memory != NULL,
        "disabled prediction modes must still initialize the DLL-owned database");
    CHECK(GetFileAttributesA(missing_path) != INVALID_FILE_ATTRIBUTES,
        "DLL must create the GBPM file even when both prediction modes are zero");
    WdnpGbMemoryGetDiagnostic(diagnostic_path, MAX_PATH, diagnostic_result,
        sizeof(diagnostic_result), diagnostic_stage, sizeof(diagnostic_stage),
        &diagnostic_error, &diagnostic_nodes, &diagnostic_eligible);
    CHECK(strcmp(diagnostic_result, "waiting-for-training-data") == 0 &&
          diagnostic_error == ERROR_SUCCESS && diagnostic_nodes == 0u &&
          diagnostic_eligible == 0u && strstr(diagnostic_path, ".disabled") != NULL,
        "empty runtime diagnostics must report waiting-for-training-data and zero learned nodes");
    WdnpGbMemoryStop(empty_memory);
    empty_memory = NULL;
    DeleteFileA(missing_path);

    CHECK(WdnpGbMemoryStart(argv[3], 1u, 2u, GBM_TEST_GAP_SPLIT_US,
        GBM_TEST_MIN_BURSTS, GBM_TEST_MIN_SESSIONS,
        GBM_TEST_MAX_CV_PERMILLE) == NULL,
        "corrupt database must fail closed at startup");

    CHECK(sprintf_s(missing_path, MAX_PATH, "%s.missing", argv[1]) >= 0,
        "missing database path construction failed");
    DeleteFileA(missing_path);
    empty_memory = WdnpGbMemoryStart(missing_path, 1u, 2u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE);
    CHECK(empty_memory != NULL,
        "missing database should start in empty fail-closed observer mode");
    ZeroMemory(&inbound_flow, sizeof(inbound_flow));
    WdnpGbMemoryObserve(empty_memory, &inbound_flow, 0u,
        GBM_TEST_PROTOCOL, GBM_TEST_PACKET_SIZE, 1000000ULL, 0u);
    CHECK(inbound_flow.PredictedDeadlineUs == 0u,
        "empty database must not create a prediction");
    result = WdnpGbMemoryApplyDeadline(empty_memory, &inbound_flow,
        0u, 0u, 2u, TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent && inbound_flow.MemoryOverrideActive == 0u,
        "empty database must preserve incumbent deadline");
    WdnpGbMemoryStop(empty_memory);
    empty_memory = NULL;

    memory = WdnpGbMemoryStart(argv[1], 1u, 2u, GBM_TEST_GAP_SPLIT_US,
        GBM_TEST_MIN_BURSTS, GBM_TEST_MIN_SESSIONS,
        GBM_TEST_MAX_CV_PERMILLE);
    CHECK(memory != NULL, "valid database failed to load");
    WdnpGbMemoryGetDiagnostic(diagnostic_path, MAX_PATH, diagnostic_result,
        sizeof(diagnostic_result), diagnostic_stage, sizeof(diagnostic_stage),
        &diagnostic_error, &diagnostic_nodes, &diagnostic_eligible);
    CHECK(strcmp(diagnostic_result, "loaded") == 0 &&
          diagnostic_error == ERROR_SUCCESS && diagnostic_nodes > 1u &&
          diagnostic_eligible > 0u,
        "loaded database diagnostics must expose node and eligible-node counts");
    generation1 = WdnpGbMemoryGeneration(memory);
    CHECK(generation1 != 0u, "initial database generation must be nonzero");

    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 1000000ULL, 0u);
    predicted = flow.PredictedDeadlineUs;
    CHECK(predicted > 1000000ULL,
        "eligible outbound root must produce a predicted deadline");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == predicted && flow.MemoryOverrideActive == 1u,
        "active Logic 0 outbound node should override in mode 2");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 1u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent && flow.MemoryOverrideActive == 0u,
        "mode 1 must remain observe-only");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 1 mask must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 2u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 2 mask must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 3u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 3 mask must preserve incumbent");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        FALSE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "disabled predictive timer must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, FALSE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "disabled direction must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, FALSE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "prediction disallowed must preserve incumbent");

    flow.DisabledUntilBurstEnd = 1u;
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent, "disabled burst must preserve incumbent");
    flow.DisabledUntilBurstEnd = 0u;

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1000000ULL, 0u);
    CHECK(result == 0u && flow.MemoryOverrideActive == 0u,
        "cold arm must be denied when cold-arm config is off");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, TRUE, 8u, 1000000ULL, 0u);
    CHECK(result == predicted && flow.MemoryOverrideActive == 1u,
        "eligible Logic 0 node may cold-arm only when explicitly enabled");

    ZeroMemory(&inbound_flow, sizeof(inbound_flow));
    WdnpGbMemoryObserve(memory, &inbound_flow, 1u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 1000000ULL, 0u);
    CHECK(inbound_flow.PredictedDeadlineUs == 0u,
        "outbound-only database must not predict inbound");
    result = WdnpGbMemoryApplyDeadline(memory, &inbound_flow, 1u, 0u, 2u,
        TRUE, TRUE, TRUE, TRUE, 8u, 1000000ULL, incumbent);
    CHECK(result == incumbent,
        "direction-mismatched database node must preserve incumbent");

    CHECK(replace_file_atomically(argv[2], argv[1], 5u),
        "atomic replacement with second valid database failed");
    CHECK(wait_for_generation(memory, generation1, 7000u),
        "valid hot reload did not advance database generation");
    generation2 = WdnpGbMemoryGeneration(memory);
    CHECK(generation2 != generation1, "valid reload generation must change");

    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 2000000ULL, 1u);
    CHECK(flow.DatabaseGeneration == generation2,
        "flow state must reset to the new database generation");
    predicted = flow.PredictedDeadlineUs;
    CHECK(predicted > 2000000ULL, "reloaded Logic 1 node must predict");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 2000000ULL, incumbent);
    CHECK(result == predicted && flow.MemoryOverrideActive == 1u,
        "reloaded Logic 1 active mask should override");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 2000000ULL, incumbent);
    CHECK(result == incumbent,
        "reloaded database must not leak Logic 1 activation into Logic 0");

    CHECK(replace_file_atomically(argv[3], argv[1], 10u),
        "atomic replacement with corrupt database failed");
    Sleep(1800u);
    CHECK(WdnpGbMemoryGeneration(memory) == generation2,
        "corrupt hot reload must not replace the validated snapshot");
    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 3000000ULL, 1u);
    predicted = flow.PredictedDeadlineUs;
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 3000000ULL, incumbent);
    CHECK(predicted > 3000000ULL && result == predicted,
        "prior validated snapshot must remain active after corrupt reload");

    for (i = 0; i < GBM_TEST_WORKERS; ++i) {
        contexts[i].Memory = memory;
        contexts[i].WorkerId = i;
        threads[i] = CreateThread(NULL, 0, memory_worker,
            &contexts[i], 0, NULL);
        CHECK(threads[i] != NULL, "failed to create concurrent memory worker");
    }
    wait_result = WaitForMultipleObjects(GBM_TEST_WORKERS, threads, TRUE, 20000u);
    CHECK(wait_result == WAIT_OBJECT_0,
        "concurrent memory workers failed or timed out");
    for (i = 0; i < GBM_TEST_WORKERS; ++i) {
        CloseHandle(threads[i]);
        threads[i] = NULL;
    }

    stats = WdnpGbMemoryStatsJson(memory);
    CHECK(stats != NULL, "memory stats JSON allocation failed");
    CHECK(strstr(stats, "\"logic1\"") != NULL &&
          strstr(stats, "\"lookups\":") != NULL,
          "memory stats JSON must include per-logic counters");
    HeapFree(GetProcessHeap(), 0, stats);
    stats = NULL;

    CHECK(MultiByteToWideChar(CP_ACP, 0, argv[4], -1,
        builder_path, MAX_PATH) != 0,
        "trainer script path conversion failed");
    CHECK(MultiByteToWideChar(CP_ACP, 0, argv[5], -1,
        training_directory, MAX_PATH) != 0,
        "training trace directory conversion failed");
    CHECK(SetEnvironmentVariableW(L"NP_GBPM_BUILDER", builder_path),
        "could not point runtime trainer at the repository builder");
    CHECK(sprintf_s(training_database, MAX_PATH, "%s.training", argv[1]) >= 0,
        "training database path construction failed");
    DeleteFileA(training_database);
    CHECK(CopyFileA(argv[2], training_database, FALSE),
        "could not stage a valid prior database for incremental training");
    training_memory = WdnpGbMemoryStart(training_database, 1u, 2u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE);
    CHECK(training_memory != NULL,
        "incremental training memory failed to load prior GBPM");
    CHECK(_snwprintf_s(training_trace, MAX_PATH, _TRUNCATE,
        L"%s\\traffic-trace-cycle-0003.bin", training_directory) >= 0,
        "live trace path construction failed");
    CHECK(_snwprintf_s(retry_trace, MAX_PATH, _TRUNCATE,
        L"%s\\retry-copy.bin", training_directory) >= 0,
        "retry trace path construction failed");
    CHECK(_snwprintf_s(junk_log, MAX_PATH, _TRUNCATE,
        L"%s\\traffic-trace-junk.log", training_directory) >= 0,
        "trace junk manifest path construction failed");
    CHECK(CopyFileW(training_trace, retry_trace, FALSE),
        "could not preserve trace bytes for crash-retry test");
    generation1 = WdnpGbMemoryGeneration(training_memory);
    CHECK(WdnpGbMemoryTrainFromTraceDirectory(training_memory,
        training_directory),
        "10-minute trainer failed to merge the completed trace batch");
    CHECK(WdnpGbMemoryGeneration(training_memory) != generation1,
        "successful 10-minute training did not publish a new generation");
    CHECK(MoveFileExW(retry_trace, training_trace,
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
        "could not restore the same trace to simulate a post-publication retry");
    generation1 = WdnpGbMemoryGeneration(training_memory);
    CHECK(WdnpGbMemoryTrainFromTraceDirectory(training_memory,
        training_directory),
        "trainer failed to accept an already-processed trace retry");
    CHECK(WdnpGbMemoryGeneration(training_memory) != generation1,
        "duplicate-only retry did not validate and republish the existing model");
    CHECK(GetFileAttributesW(junk_log) != INVALID_FILE_ATTRIBUTES &&
          GetFileAttributesW(training_trace) == INVALID_FILE_ATTRIBUTES,
        "successfully trained BIN was not retired into the junk manifest");
    WdnpGbMemoryStop(training_memory);
    training_memory = NULL;
    SetEnvironmentVariableW(L"NP_GBPM_BUILDER", NULL);

    WdnpGbMemoryStop(memory);
    memory = NULL;
    DeleteFileA(missing_path);
    printf("PASS GameBubble Pattern Memory C runtime, reload and concurrency tests\n");
    return 0;
}
