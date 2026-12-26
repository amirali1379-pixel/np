#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdint.h>
#include <stdlib.h>
#include <winioctl.h>
#include "windivert_np_gamebubble_memory.h"

#ifdef WDNP_GB_TEST_HOOKS
UINT32 WdnpGbMemoryTestGapBucket(UINT64 gap);
UINT32 WdnpGbMemoryTestSizeBucket(UINT32 size);
#endif

#define GBM_TEST_GAP_SPLIT_US 200000u
#define GBM_TEST_MIN_BURSTS 5u
#define GBM_TEST_MIN_SESSIONS 2u
#define GBM_TEST_MAX_CV_PERMILLE 500u
#define GBM_TEST_PROTOCOL 17u
#define GBM_TEST_PACKET_SIZE 100u
#define GBM_TEST_WORKERS 4u
#define GBM_TEST_ITERATIONS 2000u

#pragma pack(push, 1)
typedef struct _GBTR_TEST_HEADER {
    UINT32 Magic;
    UINT16 Version;
    UINT16 HeaderBytes;
    UINT32 RecordBytes;
    UINT32 Flags;
    UINT64 Salt;
    UINT64 Reserved;
} GBTR_TEST_HEADER;
typedef struct _GBTR_TEST_RECORD {
    UINT64 TimestampUs;
    UINT32 FlowId;
    UINT32 PacketSize;
    UINT8 Direction;
    UINT8 Protocol;
    UINT16 Reserved;
} GBTR_TEST_RECORD;
#pragma pack(pop)

static int write_killed_trace(const char *path)
{
    HANDLE file;
    GBTR_TEST_HEADER header = { 0x52544247u, 1u, 32u, 20u, 0u, 0u, 0u };
    GBTR_TEST_RECORD records[9];
    DWORD written = 0;
    UINT32 flow, packet;
    file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 20;
    if (!WriteFile(file, &header, sizeof(header), &written, NULL) ||
        written != sizeof(header)) { CloseHandle(file); return 21; }
    for (flow = 0; flow < 3u; ++flow) {
        for (packet = 0; packet < 3u; ++packet) {
            GBTR_TEST_RECORD *record = &records[flow * 3u + packet];
            record->TimestampUs = 50000000ULL + (UINT64)flow * 1000000ULL +
                (UINT64)packet * (packet == 2u ? 3000ULL : 1000ULL);
            record->FlowId = flow + 1u;
            record->PacketSize = GBM_TEST_PACKET_SIZE;
            record->Direction = 0u;
            record->Protocol = GBM_TEST_PROTOCOL;
            record->Reserved = 0u;
        }
    }
    if (!WriteFile(file, records, sizeof(records), &written, NULL) ||
        written != sizeof(records) || !FlushFileBuffers(file)) {
        CloseHandle(file); return 22;
    }
    /* Parent terminates this writer before it can append a GBTR footer. */
    Sleep(INFINITE);
    CloseHandle(file);
    return 0;
}

static BOOL launch_killed_trace_writer(const WCHAR *trace_path)
{
    char executable[MAX_PATH], path[MAX_PATH], command[MAX_PATH * 3];
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    DWORD wait;
    LARGE_INTEGER size;
    HANDLE trace_file = INVALID_HANDLE_VALUE;
    UINT32 attempts;
    if (!GetModuleFileNameA(NULL, executable, MAX_PATH)) return FALSE;
    if (!WideCharToMultiByte(CP_ACP, 0, trace_path, -1,
            path, MAX_PATH, NULL, NULL)) return FALSE;
    if (sprintf_s(command, sizeof(command),
            "\"%s\" --write-killed-trace \"%s\"", executable, path) < 0)
        return FALSE;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    if (!CreateProcessA(executable, command, NULL, NULL, FALSE,
            CREATE_NO_WINDOW, NULL, NULL, &startup, &process))
        return FALSE;
    for (attempts = 0u; attempts < 100u; ++attempts) {
        trace_file = CreateFileW(trace_path, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (trace_file != INVALID_HANDLE_VALUE &&
            GetFileSizeEx(trace_file, &size) &&
            size.QuadPart >= (LONGLONG)(sizeof(GBTR_TEST_HEADER) +
                                        9u * sizeof(GBTR_TEST_RECORD)))
            break;
        if (trace_file != INVALID_HANDLE_VALUE) CloseHandle(trace_file);
        trace_file = INVALID_HANDLE_VALUE;
        Sleep(50u);
    }
    if (trace_file != INVALID_HANDLE_VALUE) CloseHandle(trace_file);
    if (attempts == 100u) {
        TerminateProcess(process.hProcess, 23u);
        WaitForSingleObject(process.hProcess, 5000u);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return FALSE;
    }
    if (!TerminateProcess(process.hProcess, 24u)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return FALSE;
    }
    wait = WaitForSingleObject(process.hProcess, 5000u);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return wait == WAIT_OBJECT_0;
}

static VOID dump_training_status(const WCHAR *directory)
{
    WCHAR path[MAX_PATH];
    HANDLE file;
    char buffer[16384];
    DWORD read_bytes = 0;
    if (_snwprintf_s(path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", directory) < 0) return;
    file = CreateFileW(path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    if (ReadFile(file, buffer, sizeof(buffer) - 1u, &read_bytes, NULL) &&
        read_bytes != 0u) {
        memset(&buffer[read_bytes], 0, 1u);
        fprintf(stderr, "TRAINING STATUS LOG:\n%s\n", buffer);
    }
    CloseHandle(file);
}


static BOOL create_empty_csv(const WCHAR *path)
{
    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    CloseHandle(file);
    return TRUE;
}

static BOOL create_sparse_overflow_file(const WCHAR *path)
{
    HANDLE file;
    LARGE_INTEGER end;
    DWORD returned = 0;
    file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0,
                         &returned, NULL)) {
        CloseHandle(file);
        return FALSE;
    }
    end.QuadPart = 513LL * 1024LL * 1024LL;
    if (!SetFilePointerEx(file, end, NULL, FILE_BEGIN) || !SetEndOfFile(file)) {
        CloseHandle(file);
        return FALSE;
    }
    CloseHandle(file);
    return TRUE;
}



#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, message); \
            return 1; \
        } \
    } while (0)

static BOOL check_legacy_database(const char *path)
{
    WDNP_GB_MEMORY *memory;
    WDNP_GB_MEMORY_FLOW flow;
    BOOL ok = FALSE;
    memory = WdnpGbMemoryStart(path, 1u, 2u, GBM_TEST_GAP_SPLIT_US,
        GBM_TEST_MIN_BURSTS, GBM_TEST_MIN_SESSIONS,
        GBM_TEST_MAX_CV_PERMILLE, 900u);
    if (!memory) {
        fprintf(stderr, "LEGACY LOAD FAILED: %s\\n", path);
        return FALSE;
    }
    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 1000000ULL, 0u);
    if (flow.CurrentNode == 0u || flow.PredictedDeadlineUs != 0u) {
        fprintf(stderr, "LEGACY ROOT STATE: node=%u deadline=%llu p50=%llu\\n",
            flow.CurrentNode, (unsigned long long)flow.PredictedDeadlineUs,
            (unsigned long long)flow.PredictedIntervalUs);
        goto done;
    }
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 1001000ULL, 0u);
    if (flow.PredictedDeadlineUs <= 1001000ULL) {
        fprintf(stderr, "LEGACY CHILD STATE: node=%u deadline=%llu p50=%llu\\n",
            flow.CurrentNode, (unsigned long long)flow.PredictedDeadlineUs,
            (unsigned long long)flow.PredictedIntervalUs);
        goto done;
    }
    ok = TRUE;
done:
    WdnpGbMemoryStop(memory);
    return ok;
}

static BOOL check_suffix_fallback_database(const char *path)
{
    WDNP_GB_MEMORY *memory;
    WDNP_GB_MEMORY_FLOW flow;
    UINT64 base = 10000000ULL;
    memory = WdnpGbMemoryStart(path, 1u, 2u, GBM_TEST_GAP_SPLIT_US,
        GBM_TEST_MIN_BURSTS, GBM_TEST_MIN_SESSIONS,
        GBM_TEST_MAX_CV_PERMILLE, 900u);
    if (!memory) return FALSE;
    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL, 64u,
        base, 0u);
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL, 128u,
        base + 1000u, 0u);
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL, 256u,
        base + 3000u, 0u);
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL, 512u,
        base + 43000u, 0u);
    {
        BOOL ok = flow.CurrentNode != 0u &&
                  flow.PredictedDeadlineUs == base + 49000u;
        WdnpGbMemoryStop(memory);
        return ok;
    }
}

static BOOL check_cooldown_database(const char *path)
{
    WDNP_GB_MEMORY *memory;
    WDNP_GB_MEMORY_FLOW flow;
    UINT64 timestamp = 50000000ULL;
    UINT32 i;
    BOOL ok = FALSE;
    memory = WdnpGbMemoryStart(path, 1u, 2u, GBM_TEST_GAP_SPLIT_US,
        GBM_TEST_MIN_BURSTS, GBM_TEST_MIN_SESSIONS,
        GBM_TEST_MAX_CV_PERMILLE, 900u);
    if (!memory) return FALSE;
    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, timestamp, 0u);
    if (flow.PredictedDeadlineUs <= timestamp) goto done;
    timestamp += 1000u;
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, timestamp, 0u);
    if (flow.PredictedDeadlineUs <= timestamp) goto done;
    timestamp += 5000u;
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, timestamp, 0u);
    if (flow.PredictedDeadlineUs <= timestamp) goto done;
    timestamp += 5000u;
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, timestamp, 0u);
    if (flow.PredictedDeadlineUs != 0u || flow.CooldownPackets != 32u)
        goto done;
    for (i = 0u; i < 32u; ++i) {
        timestamp += 5000u;
        WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
            GBM_TEST_PACKET_SIZE, timestamp, 0u);
        if (flow.PredictedDeadlineUs != 0u) goto done;
    }
    if (flow.CooldownPackets != 0u) goto done;
    timestamp += 5000u;
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, timestamp, 0u);
    ok = flow.PredictedDeadlineUs > timestamp;
done:
    WdnpGbMemoryStop(memory);
    return ok;
}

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

#ifdef WDNP_GB_TEST_HOOKS
static int print_bucket_table(int argc, char **argv)
{
    int i;
    for (i = 2; i < argc; ++i) {
        if (argv[i][0] == 'G' && argv[i][1] == ':') {
            UINT64 value = _strtoui64(argv[i] + 2, NULL, 10);
            printf("G:%llu:%u\n", (unsigned long long)value,
                   WdnpGbMemoryTestGapBucket(value));
        } else if (argv[i][0] == 'S' && argv[i][1] == ':') {
            UINT32 value = (UINT32)strtoul(argv[i] + 2, NULL, 10);
            printf("S:%u:%u\n", value, WdnpGbMemoryTestSizeBucket(value));
        } else {
            return 29;
        }
    }
    return 0;
}
#endif

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-killed-trace") == 0)
        return write_killed_trace(argv[2]);
#ifdef WDNP_GB_TEST_HOOKS
    if (argc >= 2 && strcmp(argv[1], "--bucket-table") == 0)
        return print_bucket_table(argc, argv);
#endif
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
    WCHAR training_directory[MAX_PATH], archive_directory[MAX_PATH];
    WCHAR training_trace[MAX_PATH], retry_trace[MAX_PATH], second_trace[MAX_PATH];
    WCHAR csv_path[MAX_PATH], second_csv_path[MAX_PATH], junk_log[MAX_PATH];
    WCHAR quota_path[MAX_PATH], status_path[MAX_PATH];
    UINT32 diagnostic_error, diagnostic_nodes, diagnostic_eligible;
    HANDLE threads[GBM_TEST_WORKERS];
    HANDLE status_file;
    char status_text[16384];
    DWORD status_bytes = 0u;
    GBM_WORKER_CONTEXT contexts[GBM_TEST_WORKERS];
    UINT32 i;
    DWORD wait_result;

    CHECK(argc == 10,
        "expected valid-a.gbpm valid-b.gbpm corrupt.gbpm builder.py trace-directory legacy-v4.gbpm legacy-v5.gbpm suffix.gbpm cooldown.gbpm");
    CHECK(check_legacy_database(argv[6]),
        "GBPM v4 loader must map legacy nodes and preserve predictions");
    CHECK(check_legacy_database(argv[7]),
        "GBPM v5 loader must map legacy nodes and preserve predictions");
    CHECK(check_suffix_fallback_database(argv[8]),
        "suffix link must recover an eligible context after an unseen middle context");
    CHECK(check_cooldown_database(argv[9]),
        "packet cooldown must expire after exactly 32 subsequent packets");

    CHECK(sprintf_s(missing_path, MAX_PATH, "%s.disabled", argv[1]) >= 0,
        "disabled-mode database path construction failed");
    DeleteFileA(missing_path);
    empty_memory = WdnpGbMemoryStart(missing_path, 0u, 0u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE, 900u);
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
        GBM_TEST_MAX_CV_PERMILLE, 900u) == NULL,
        "corrupt database must fail closed at startup");

    CHECK(sprintf_s(missing_path, MAX_PATH, "%s.missing", argv[1]) >= 0,
        "missing database path construction failed");
    DeleteFileA(missing_path);
    empty_memory = WdnpGbMemoryStart(missing_path, 1u, 2u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE, 900u);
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
        GBM_TEST_MAX_CV_PERMILLE, 900u);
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
    CHECK(flow.CurrentNode != 0u && flow.PredictedDeadlineUs == 0u,
        "ineligible root must retain context without publishing a deadline");
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 1001000ULL, 0u);
    predicted = flow.PredictedDeadlineUs;
    CHECK(predicted > 1001000ULL,
        "eligible child context must produce a predicted deadline after the second packet");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == predicted && flow.MemoryOverrideActive == 1u,
        "active Logic 0 outbound node should override in mode 2");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 1u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent && flow.MemoryOverrideActive == 0u,
        "mode 1 must remain observe-only");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 1 mask must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 2u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 2 mask must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 3u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "inactive Logic 3 mask must preserve incumbent");

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        FALSE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "disabled predictive timer must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, FALSE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "disabled direction must preserve incumbent");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, FALSE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "prediction disallowed must preserve incumbent");

    flow.CooldownPackets = 1u;
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, incumbent);
    CHECK(result == incumbent, "active packet cooldown must preserve incumbent");
    flow.CooldownPackets = 0u;

    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 1001000ULL, 0u);
    CHECK(result == 0u && flow.MemoryOverrideActive == 0u,
        "cold arm must be denied when cold-arm config is off");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, TRUE, 8u, 1001000ULL, 0u);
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
    CHECK(flow.DatabaseGeneration == generation2 &&
          flow.CurrentNode != 0u && flow.PredictedDeadlineUs == 0u,
        "flow state must reset to the new database generation and retain the ineligible root");
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 2001000ULL, 1u);
    predicted = flow.PredictedDeadlineUs;
    CHECK(predicted > 2001000ULL, "reloaded Logic 1 child context must predict");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 2001000ULL, incumbent);
    CHECK(result == predicted && flow.MemoryOverrideActive == 1u,
        "reloaded Logic 1 active mask should override");
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 2001000ULL, incumbent);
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
    CHECK(flow.DatabaseGeneration == generation2 &&
          flow.CurrentNode != 0u && flow.PredictedDeadlineUs == 0u,
        "corrupt reload must preserve the validated snapshot's ineligible root context");
    WdnpGbMemoryObserve(memory, &flow, 0u, GBM_TEST_PROTOCOL,
        GBM_TEST_PACKET_SIZE, 3001000ULL, 1u);
    predicted = flow.PredictedDeadlineUs;
    result = WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 1u, 2u,
        TRUE, TRUE, TRUE, FALSE, 8u, 3001000ULL, incumbent);
    CHECK(predicted > 3001000ULL && result == predicted,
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
    CHECK(strstr(stats, "drift_guard_activations") != NULL &&
          strstr(stats, "drift_guard_shadowed_packets") != NULL,
          "memory stats JSON must expose Drift Guard activation and shadow counts");
    HeapFree(GetProcessHeap(), 0, stats);
    stats = NULL;

    CHECK(MultiByteToWideChar(CP_ACP, 0, argv[5], -1,
        training_directory, MAX_PATH) != 0,
        "training trace directory path conversion failed");
    CHECK(sprintf_s(training_database, MAX_PATH, "%s.training", argv[1]) >= 0,
        "training database path construction failed");
    DeleteFileA(training_database);
    CHECK(CopyFileA(argv[2], training_database, FALSE),
        "could not stage a valid prior database for incremental training");
    training_memory = WdnpGbMemoryStart(training_database, 1u, 2u,
        GBM_TEST_GAP_SPLIT_US, GBM_TEST_MIN_BURSTS,
        GBM_TEST_MIN_SESSIONS, GBM_TEST_MAX_CV_PERMILLE, 750u);
    CHECK(training_memory != NULL,
        "incremental training memory failed to load prior GBPM");
    CHECK(_snwprintf_s(training_trace, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-cycle-0003.bin", training_directory) >= 0,
        "live trace path construction failed");
    CHECK(_snwprintf_s(retry_trace, MAX_PATH, _TRUNCATE,
        L"%ls\\retry-copy.bin", training_directory) >= 0,
        "retry trace path construction failed");
    CHECK(_snwprintf_s(junk_log, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-junk.log", training_directory) >= 0,
        "trace junk manifest path construction failed");
    CHECK(_snwprintf_s(csv_path, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-cycle-0003-baseline.csv", training_directory) >= 0 &&
        create_empty_csv(csv_path),
        "could not create first-round CSV sidecar");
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
    CHECK(WdnpGbMemoryGeneration(training_memory) == generation1,
        "duplicate-only retry changed the model generation or applied decay twice");
    CHECK(GetFileAttributesW(junk_log) != INVALID_FILE_ATTRIBUTES &&
          GetFileAttributesW(training_trace) == INVALID_FILE_ATTRIBUTES &&
          GetFileAttributesW(csv_path) == INVALID_FILE_ATTRIBUTES,
        "first-round consumed BIN and matching CSV were not retired");

    CHECK(_snwprintf_s(second_trace, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-cycle-0004.bin", training_directory) >= 0,
        "second-round killed trace path construction failed");
    CHECK(_snwprintf_s(second_csv_path, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-cycle-0004-baseline.csv", training_directory) >= 0 &&
        create_empty_csv(second_csv_path),
        "could not create second-round CSV sidecar");
    CHECK(launch_killed_trace_writer(second_trace),
        "capture writer child could not be killed after flushing complete records");
    CHECK(_snwprintf_s(archive_directory, MAX_PATH, _TRUNCATE,
        L"%ls\\archive", training_directory) >= 0 &&
        (CreateDirectoryW(archive_directory, NULL) ||
         GetLastError() == ERROR_ALREADY_EXISTS),
        "could not create quota archive directory");
    CHECK(_snwprintf_s(quota_path, MAX_PATH, _TRUNCATE,
        L"%ls\\archive\\traffic-trace-quota-overflow.bin", training_directory) >= 0 &&
        create_sparse_overflow_file(quota_path),
        "could not create sparse quota-overflow fixture");
    generation1 = WdnpGbMemoryGeneration(training_memory);
    if (!WdnpGbMemoryTrainFromTraceDirectory(training_memory,
            training_directory)) {
        dump_training_status(training_directory);
        CHECK(FALSE,
            "second training cycle failed to recover and merge the killed capture");
    }
    CHECK(WdnpGbMemoryGeneration(training_memory) != generation1,
        "second training cycle did not publish a merged generation");
    CHECK(GetFileAttributesW(second_trace) == INVALID_FILE_ATTRIBUTES &&
          GetFileAttributesW(second_csv_path) == INVALID_FILE_ATTRIBUTES,
        "second-round recovered BIN and matching CSV were not retired");
    CHECK(GetFileAttributesW(quota_path) == INVALID_FILE_ATTRIBUTES,
        "512 MiB recursive storage cap did not remove the oldest overflow file");
    CHECK(_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
        L"%ls\\gbmem-status.txt", training_directory) >= 0,
        "trainer status path construction failed");
    status_file = CreateFileW(status_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(status_file != INVALID_HANDLE_VALUE,
        "trainer status file was not created");
    if (status_file != INVALID_HANDLE_VALUE) {
        CHECK(ReadFile(status_file, status_text, sizeof(status_text) - 1u,
            &status_bytes, NULL),
            "could not read trainer status log");
        memset(&status_text[status_bytes], 0, 1u);
        CloseHandle(status_file);
    }
    CHECK(strstr(status_text, "trainer=native") != NULL &&
          strstr(status_text, "decay_permille=750") != NULL &&
          strstr(status_text, "eligible_nodes=") != NULL,
        "native trainer status is missing decay or eligibility diagnostics");
    WdnpGbMemoryStop(training_memory);
    training_memory = NULL;

    WdnpGbMemoryStop(memory);
    memory = NULL;
    DeleteFileA(missing_path);
    printf("PASS GameBubble Pattern Memory C runtime, reload and concurrency tests\n");
    return 0;
}
