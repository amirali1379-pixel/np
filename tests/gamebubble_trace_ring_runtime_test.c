#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "windivert_np_gamebubble_trace.h"

#define GBTR_TEST_MAGIC 0x52544247u
#define GBTR_TEST_FOOTER_MAGIC 0x46544247u
#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, message); \
            return 1; \
        } \
    } while (0)

#pragma pack(push, 1)
typedef struct _GBTR_TEST_HEADER {
    UINT32 Magic;
    UINT16 Version;
    UINT16 HeaderBytes;
    UINT32 RecordBytes;
    UINT32 Flags;
    UINT64 ReservedSalt;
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

typedef struct _GBTR_TEST_FOOTER {
    UINT32 Magic;
    UINT32 Bytes;
    UINT64 RecordsWritten;
    UINT64 RecordsDropped;
} GBTR_TEST_FOOTER;
#pragma pack(pop)

BOOL WdnpGbTraceTestPauseWriters(WDNP_GB_TRACE *trace);
VOID WdnpGbTraceTestForceRingFull(WDNP_GB_TRACE *trace, BOOL baseline);
BOOL WdnpGbTraceTestResetAndResume(WDNP_GB_TRACE *trace);

VOID WdxControlLogAt(UINT32 level, const char *format, ...)
{
    UNREFERENCED_PARAMETER(level);
    UNREFERENCED_PARAMETER(format);
}

static BOOL read_file(const char *path, BYTE **data, DWORD *bytes)
{
    HANDLE file;
    LARGE_INTEGER size;
    DWORD read_bytes = 0;
    BYTE *buffer;

    file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        size.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(file);
        return FALSE;
    }
    buffer = (BYTE *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart);
    if (!buffer) {
        CloseHandle(file);
        return FALSE;
    }
    if (!ReadFile(file, buffer, (DWORD)size.QuadPart, &read_bytes, NULL) ||
        read_bytes != (DWORD)size.QuadPart) {
        HeapFree(GetProcessHeap(), 0, buffer);
        CloseHandle(file);
        return FALSE;
    }
    CloseHandle(file);
    *data = buffer;
    *bytes = read_bytes;
    return TRUE;
}

typedef struct _GBTR_CONCURRENT_PRODUCER {
    WDNP_GB_TRACE *Trace;
    WDNP_FLOW_KEY Key;
    HANDLE StartEvent;
    UINT32 ProducerIndex;
    UINT32 RecordCount;
} GBTR_CONCURRENT_PRODUCER;

static DWORD WINAPI gbtr_concurrent_producer(LPVOID context)
{
    GBTR_CONCURRENT_PRODUCER *producer =
        (GBTR_CONCURRENT_PRODUCER *)context;
    UINT32 i;
    if (WaitForSingleObject(producer->StartEvent, INFINITE) != WAIT_OBJECT_0)
        return 1u;
    for (i = 0; i < producer->RecordCount; ++i) {
        UINT64 sequence = (UINT64)producer->ProducerIndex *
            producer->RecordCount + i + 1u;
        UINT64 timestamp = 1000000ULL + sequence * 1000ULL;
        WdnpGbTraceRecord(producer->Trace, &producer->Key, 0u, 100u,
                          timestamp);
        WdnpGbTraceRecordBaseline(producer->Trace, &producer->Key, 0u,
                                  producer->ProducerIndex % 4u, timestamp,
                                  timestamp + 1000ULL);
    }
    return 0u;
}

int main(int argc, char **argv)
{
    WDNP_CFG_GAME_BUBBLE cfg;
    WDNP_GB_TRACE *trace;
    WDNP_FLOW_KEY key;
    BOOL enabled = FALSE;
    UINT64 written = 0, dropped = 0, file_bytes = 0;
    UINT64 baseline_written = 0, baseline_dropped = 0, baseline_bytes = 0;
    char pattern[MAX_PATH], trace_directory[MAX_PATH];
    char primary_path[MAX_PATH], baseline_path[MAX_PATH];
    WIN32_FIND_DATAA find_data;
    HANDLE find;
    BYTE *primary_data = NULL;
    DWORD primary_bytes = 0;
    GBTR_TEST_HEADER *header;
    GBTR_TEST_FOOTER *footer;
    FILE *baseline_file = NULL;
    char *baseline_data = NULL;
    long baseline_size;
    unsigned long long csv_written = 0, csv_dropped = 0;
    char *csv_footer;

    if (argc == 3 && strcmp(argv[1], "--hold-for-kill") == 0) {
        ZeroMemory(&cfg, sizeof(cfg));
        cfg.TrafficTraceEnabled = TRUE;
        if (!SetEnvironmentVariableA("LOCALAPPDATA", argv[2])) return 2;
        trace = WdnpGbTraceStart(&cfg);
        if (!trace) return 3;
        ZeroMemory(&key, sizeof(key));
        key.Family = 4u;
        key.Protocol = 17u;
        key.SrcPort = 27015u;
        key.DstPort = 27016u;
        key.SrcIP[0] = 0x0A000001u;
        key.DstIP[0] = 0x0A000002u;
        WdnpGbTraceRecord(trace, &key, 0u, 100u, 1000000ULL);
        Sleep(1000u);
        /* Parent test terminates this process deliberately. Do not stop the
         * writer: the resulting trace must have no footer and be recoverable. */
        for (;;) Sleep(1000u);
    }

    CHECK(argc == 2, "expected one trace output directory");
    ZeroMemory(&cfg, sizeof(cfg));
    cfg.TrafficTraceEnabled = TRUE;
    /* Match the production configuration: TrafficTraceDirectory is blank,
     * so the recorder must create %LOCALAPPDATA%\\NP\\GameBubble itself. */
    CHECK(SetEnvironmentVariableA("LOCALAPPDATA", argv[1]),
        "failed to override LOCALAPPDATA for isolated test");
    CHECK(sprintf_s(trace_directory, MAX_PATH, "%s\\NP\\GameBubble",
        argv[1]) >= 0, "default trace directory construction failed");

    /* With an explicit GBPM path and no trace directory, raw .bin
     * captures must be created beside the requested database, including
     * when LOCALAPPDATA is unavailable to the Gateway process. */
    {
        char custom_root[MAX_PATH], custom_db[MAX_PATH], custom_pattern[MAX_PATH];
        WIN32_FIND_DATAA custom_find_data;
        HANDLE custom_find;
        CHECK(sprintf_s(custom_root, MAX_PATH, "%s\\custom path with spaces",
            argv[1]) >= 0, "custom trace root construction failed");
        CHECK(sprintf_s(custom_db, MAX_PATH, "%s\\traffic-memory.gbpm",
            custom_root) >= 0, "custom GBPM path construction failed");
        CHECK(strcpy_s(cfg.PatternMemoryDatabasePath, MAX_PATH, custom_db) == 0,
            "custom GBPM path assignment failed");
        CHECK(SetEnvironmentVariableA("LOCALAPPDATA", NULL),
            "failed to clear LOCALAPPDATA for fallback test");
        trace = WdnpGbTraceStart(&cfg);
        CHECK(trace != NULL,
            "trace recorder did not use the explicit GBPM parent directory");
        CHECK(sprintf_s(custom_pattern, MAX_PATH, "%s\\traffic-trace-*.bin",
            custom_root) >= 0, "custom trace search path construction failed");
        custom_find = FindFirstFileA(custom_pattern, &custom_find_data);
        CHECK(custom_find != INVALID_HANDLE_VALUE,
            "trace .bin was not created beside explicit GBPM path");
        FindClose(custom_find);
        WdnpGbTraceStop(trace);
        trace = NULL;
        SetEnvironmentVariableA("LOCALAPPDATA", argv[1]);
        cfg.PatternMemoryDatabasePath[0] = '\0';
    }

    trace = WdnpGbTraceStart(&cfg);
    CHECK(trace != NULL, "trace recorder failed to start");
    {
        DWORD attributes = GetFileAttributesA(trace_directory);
        CHECK(attributes != INVALID_FILE_ATTRIBUTES &&
              (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
            "blank TrafficTraceDirectory did not create the default directory");
    }
    CHECK(sprintf_s(pattern, MAX_PATH, "%s\\traffic-trace-*.bin",
        trace_directory) >= 0, "immediate trace search path failed");
    find = FindFirstFileA(pattern, &find_data);
    CHECK(find != INVALID_HANDLE_VALUE,
        "primary trace file was not created during WdnpGbTraceStart");
    FindClose(find);

    ZeroMemory(&key, sizeof(key));
    key.Family = 4u;
    key.Protocol = 17u;
    key.SrcPort = 27015u;
    key.DstPort = 27016u;
    key.SrcIP[0] = 0x0A000001u;
    key.DstIP[0] = 0x0A000002u;

    WdnpGbTraceRecord(trace, &key, 0u, 100u, 1000000ULL);
    WdnpGbTraceRecordBaseline(trace, &key, 0u, 0u,
        1000000ULL, 1001000ULL);
    Sleep(500u);
    WdnpGbTraceGetStats(trace, &enabled, &written, &dropped, &file_bytes);
    WdnpGbTraceGetBaselineStats(trace, &baseline_written,
        &baseline_dropped, &baseline_bytes);
    CHECK(enabled && written >= 1u && baseline_written >= 1u,
        "normal primary and baseline records were not drained");

    CHECK(WdnpGbTraceTestPauseWriters(trace),
        "failed to pause trace writer threads");
    WdnpGbTraceTestForceRingFull(trace, FALSE);
    WdnpGbTraceRecord(trace, &key, 0u, 100u, 2000000ULL);
    WdnpGbTraceTestForceRingFull(trace, TRUE);
    WdnpGbTraceRecordBaseline(trace, &key, 0u, 1u,
        2000000ULL, 2001000ULL);
    WdnpGbTraceGetStats(trace, &enabled, &written, &dropped, &file_bytes);
    WdnpGbTraceGetBaselineStats(trace, &baseline_written,
        &baseline_dropped, &baseline_bytes);
    CHECK(WdnpGbTraceTestResetAndResume(trace),
        "failed to reset and resume trace writer threads");
    CHECK(dropped >= 1u && baseline_dropped >= 1u,
        "full primary and baseline rings must count dropped records");

    WdnpGbTraceRecord(trace, &key, 1u, 120u, 3000000ULL);
    WdnpGbTraceRecordBaseline(trace, &key, 1u, 1u,
        3000000ULL, 3001000ULL);
    Sleep(500u);
    WdnpGbTraceGetStats(trace, &enabled, &written, &dropped, &file_bytes);
    WdnpGbTraceGetBaselineStats(trace, &baseline_written,
        &baseline_dropped, &baseline_bytes);
    CHECK(written >= 2u && dropped >= 1u && baseline_written >= 2u &&
          baseline_dropped >= 1u,
        "ring must resume recording after a full-ring drop");

    WdnpGbTraceStop(trace);
    trace = NULL;

    CHECK(sprintf_s(pattern, MAX_PATH, "%s\\traffic-trace-*.bin", trace_directory) >= 0,
        "primary trace search path failed");
    find = FindFirstFileA(pattern, &find_data);
    CHECK(find != INVALID_HANDLE_VALUE, "primary trace file was not created");
    CHECK(sprintf_s(primary_path, MAX_PATH, "%s\\%s",
        trace_directory, find_data.cFileName) >= 0,
        "primary trace path construction failed");
    FindClose(find);

    CHECK(read_file(primary_path, &primary_data, &primary_bytes),
        "failed to read primary trace file");
    CHECK(primary_bytes >= sizeof(GBTR_TEST_HEADER) + sizeof(GBTR_TEST_FOOTER),
        "primary trace file is truncated");
    header = (GBTR_TEST_HEADER *)primary_data;
    footer = (GBTR_TEST_FOOTER *)(primary_data + primary_bytes -
        sizeof(GBTR_TEST_FOOTER));
    CHECK(header->Magic == GBTR_TEST_MAGIC && header->Version == 1u &&
          header->HeaderBytes == sizeof(*header) &&
          header->RecordBytes == sizeof(GBTR_TEST_RECORD),
        "primary trace header is invalid");
    CHECK(footer->Magic == GBTR_TEST_FOOTER_MAGIC &&
          footer->Bytes == sizeof(*footer) &&
          footer->RecordsWritten >= 2u && footer->RecordsDropped >= 1u,
        "primary trace footer did not preserve write/drop counts");
    CHECK(primary_bytes == sizeof(*header) +
          footer->RecordsWritten * sizeof(GBTR_TEST_RECORD) +
          sizeof(*footer),
        "primary trace file contains an unexpected payload or length");
    HeapFree(GetProcessHeap(), 0, primary_data);
    primary_data = NULL;

    CHECK(strlen(primary_path) > 4u &&
          strcpy_s(baseline_path, MAX_PATH, primary_path) == 0,
        "baseline sidecar path copy failed");
    baseline_path[strlen(baseline_path) - 4u] = '\0';
    CHECK(strcat_s(baseline_path, MAX_PATH, "-baseline.csv") == 0,
        "baseline sidecar path construction failed");
    CHECK(fopen_s(&baseline_file, baseline_path, "rb") == 0 &&
          baseline_file != NULL,
        "baseline sidecar file was not created");
    CHECK(fseek(baseline_file, 0, SEEK_END) == 0,
        "baseline sidecar seek failed");
    baseline_size = ftell(baseline_file);
    CHECK(baseline_size > 0 && baseline_size < 1024 * 1024,
        "baseline sidecar size is invalid");
    rewind(baseline_file);
    baseline_data = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)baseline_size + 1u);
    CHECK(baseline_data != NULL, "baseline sidecar buffer allocation failed");
    CHECK(fread(baseline_data, 1, (SIZE_T)baseline_size, baseline_file) ==
          (SIZE_T)baseline_size,
        "baseline sidecar read failed");
    fclose(baseline_file);
    baseline_file = NULL;
    csv_footer = strstr(baseline_data, "#GBPM_BASELINE_FOOTER,");
    CHECK(csv_footer != NULL, "baseline sidecar footer is missing");
    CHECK(sscanf_s(csv_footer, "#GBPM_BASELINE_FOOTER,%llu,%llu",
        &csv_written, &csv_dropped) == 2,
        "baseline sidecar footer is malformed");
    CHECK(csv_written >= 2u && csv_dropped >= 1u,
        "baseline sidecar footer did not preserve write/drop counts");
    HeapFree(GetProcessHeap(), 0, baseline_data);

    /* The packet observer can be called by several relay workers at once.
     * Verify both MPSC rings preserve every concurrently submitted sample. */
    {
        enum { PRODUCERS = 4, RECORDS_PER_PRODUCER = 10000 };
        HANDLE threads[PRODUCERS], start_event;
        GBTR_CONCURRENT_PRODUCER producers[PRODUCERS];
        WCHAR wide_path[MAX_PATH];
        char concurrent_path[MAX_PATH];
        UINT64 concurrent_written = 0, concurrent_dropped = 0;
        UINT64 concurrent_baseline_written = 0, concurrent_baseline_dropped = 0;
        UINT64 expected = (UINT64)PRODUCERS * RECORDS_PER_PRODUCER;
        UINT32 i;
        trace = WdnpGbTraceStart(&cfg);
        CHECK(trace != NULL, "concurrent trace recorder failed to start");
        CHECK(WdnpGbTraceGetPath(trace, wide_path, MAX_PATH),
            "concurrent trace path could not be read");
        CHECK(WideCharToMultiByte(CP_ACP, 0, wide_path, -1,
            concurrent_path, MAX_PATH, NULL, NULL) != 0,
            "concurrent trace path conversion failed");
        start_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        CHECK(start_event != NULL, "concurrent producer start event failed");
        for (i = 0; i < PRODUCERS; ++i) {
            ZeroMemory(&producers[i], sizeof(producers[i]));
            producers[i].Trace = trace;
            producers[i].Key = key;
            producers[i].StartEvent = start_event;
            producers[i].ProducerIndex = i;
            producers[i].RecordCount = RECORDS_PER_PRODUCER;
            threads[i] = CreateThread(NULL, 0, gbtr_concurrent_producer,
                                      &producers[i], 0, NULL);
            CHECK(threads[i] != NULL, "concurrent producer thread creation failed");
        }
        SetEvent(start_event);
        CHECK(WaitForMultipleObjects(PRODUCERS, threads, TRUE, 30000u) ==
              WAIT_OBJECT_0, "concurrent producers did not finish");
        for (i = 0; i < PRODUCERS; ++i) CloseHandle(threads[i]);
        CloseHandle(start_event);
        Sleep(1000u);
        WdnpGbTraceGetStats(trace, &enabled, &concurrent_written,
                            &concurrent_dropped, &file_bytes);
        WdnpGbTraceGetBaselineStats(trace, &concurrent_baseline_written,
            &concurrent_baseline_dropped, &baseline_bytes);
        fprintf(stderr,
            "concurrent stats expected=%llu primary_written=%llu primary_dropped=%llu baseline_written=%llu baseline_dropped=%llu\\n",
            (unsigned long long)expected,
            (unsigned long long)concurrent_written,
            (unsigned long long)concurrent_dropped,
            (unsigned long long)concurrent_baseline_written,
            (unsigned long long)concurrent_baseline_dropped);
        CHECK(enabled && concurrent_written == expected &&
              concurrent_dropped == 0u,
            "concurrent primary producers lost or dropped records");
        CHECK(concurrent_baseline_written == expected &&
              concurrent_baseline_dropped == 0u,
            "concurrent baseline producers lost or dropped records");
        WdnpGbTraceStop(trace);
        trace = NULL;
        CHECK(read_file(concurrent_path, &primary_data, &primary_bytes),
            "failed to read concurrent primary trace");
        CHECK(primary_bytes >= sizeof(GBTR_TEST_HEADER) +
              sizeof(GBTR_TEST_FOOTER),
            "concurrent primary trace is truncated");
        header = (GBTR_TEST_HEADER *)primary_data;
        footer = (GBTR_TEST_FOOTER *)(primary_data + primary_bytes -
            sizeof(GBTR_TEST_FOOTER));
        CHECK(header->Magic == GBTR_TEST_MAGIC &&
              footer->Magic == GBTR_TEST_FOOTER_MAGIC &&
              footer->RecordsWritten == expected &&
              footer->RecordsDropped == 0u,
            "concurrent primary footer does not match submitted records");
        HeapFree(GetProcessHeap(), 0, primary_data);
        primary_data = NULL;
    }

    printf("PASS GameBubble trace ring-full, resume and shutdown tests\n");
    return 0;
}
