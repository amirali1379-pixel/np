#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "windivert_np_gamebubble_memory.h"

typedef struct _READER_CONTEXT {
    WDNP_GB_MEMORY *Memory;
    volatile LONG Stop;
    volatile LONG Failures;
} READER_CONTEXT;

static DWORD WINAPI reader_thread(LPVOID parameter)
{
    READER_CONTEXT *context = (READER_CONTEXT *)parameter;
    UINT32 i;
    for (i = 0; i < 12000u &&
         InterlockedCompareExchange(&context->Stop, 0, 0) == 0; ++i) {
        char *json = WdnpGbMemoryStatsJson(context->Memory);
        if (!json || strstr(json, "\"database_loaded\":true") == NULL)
            InterlockedIncrement(&context->Failures);
        if (json) HeapFree(GetProcessHeap(), 0, json);
        (void)WdnpGbMemoryGeneration(context->Memory);
        Sleep(1);
    }
    return 0;
}

static int wait_for_generation(WDNP_GB_MEMORY *memory, UINT32 minimum)
{
    UINT32 i;
    for (i = 0; i < 8000u; ++i) {
        if (WdnpGbMemoryGeneration(memory) >= minimum) return 1;
        Sleep(1);
    }
    return 0;
}

int main(int argc, char **argv)
{
    WDNP_GB_MEMORY *memory = NULL;
    WDNP_GB_MEMORY_FLOW flow;
    READER_CONTEXT readers = { 0 };
    HANDLE threads[4] = { NULL, NULL, NULL, NULL };
    char *json = NULL;
    UINT32 i;
    int result = 1;

    if (argc != 4) {
        fprintf(stderr, "usage: runtime-test <runtime.gbpm> <valid.gbpm> <corrupt.gbpm>\n");
        return 2;
    }

    {
        char empty_path[MAX_PATH];
        WDNP_GB_MEMORY *empty_memory;
        if (sprintf_s(empty_path, sizeof(empty_path), "%s.empty.gbpm", argv[1]) < 0)
            return 3;
        DeleteFileA(empty_path);
        empty_memory = WdnpGbMemoryStart(empty_path, 1u, 1u,
            200000u, 5u, 2u, 500u, 900u);
        if (!empty_memory) {
            fprintf(stderr, "runtime did not initialize missing database\n");
            return 4;
        }
        if (GetFileAttributesA(empty_path) == INVALID_FILE_ATTRIBUTES) {
            fprintf(stderr, "runtime did not create empty GBPM file\n");
            WdnpGbMemoryStop(empty_memory);
            return 5;
        }
        WdnpGbMemoryStop(empty_memory);
        DeleteFileA(empty_path);
    }

    if (!CopyFileA(argv[2], argv[1], FALSE)) {
        fprintf(stderr, "cannot stage initial valid database: %lu\n", GetLastError());
        return 3;
    }

    memory = WdnpGbMemoryStart(argv[1], 1u, 1u, 200000u, 5u, 2u, 500u, 900u);
    if (!memory) {
        fprintf(stderr, "valid database rejected at startup\n");
        return 4;
    }
    if (WdnpGbMemoryGeneration(memory) != 1u) {
        fprintf(stderr, "unexpected initial generation\n");
        goto cleanup;
    }

    json = WdnpGbMemoryStatsJson(memory);
    if (!json || strstr(json, "\"database_loaded\":true") == NULL ||
        strstr(json, "\"node_count\":") == NULL) {
        fprintf(stderr, "loaded database stats missing\n");
        goto cleanup;
    }
    HeapFree(GetProcessHeap(), 0, json);
    json = NULL;

    ZeroMemory(&flow, sizeof(flow));
    WdnpGbMemoryObserve(memory, &flow, 0u, 17u, 100u, 1000000u, 0u);
    if (flow.CurrentNode == 0u || flow.PredictedDeadlineUs == 0u) {
        fprintf(stderr, "valid root prefix did not produce a shadow prediction\n");
        goto cleanup;
    }
    if (WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 1u,
            TRUE, TRUE, TRUE, FALSE, 8u, 1000001u, 1234567u) != 1234567u) {
        fprintf(stderr, "Shadow mode changed incumbent deadline\n");
        goto cleanup;
    }
    if (WdnpGbMemoryApplyDeadline(memory, &flow, 0u, 0u, 2u,
            TRUE, TRUE, FALSE, FALSE, 8u, 1000001u, 1234567u) != 1234567u) {
        fprintf(stderr, "prediction-disallowed mode changed incumbent deadline\n");
        goto cleanup;
    }

    ZeroMemory(&readers, sizeof(readers));
    readers.Memory = memory;
    for (i = 0; i < 4u; ++i) {
        threads[i] = CreateThread(NULL, 0, reader_thread, &readers, 0, NULL);
        if (!threads[i]) {
            fprintf(stderr, "cannot create concurrent stats reader\n");
            goto cleanup;
        }
    }

    /* A corrupt replacement must be rejected without swapping the live snapshot. */
    Sleep(1100);
    if (!CopyFileA(argv[3], argv[1], FALSE)) {
        fprintf(stderr, "cannot stage corrupt replacement: %lu\n", GetLastError());
        goto cleanup;
    }
    Sleep(1800);
    if (WdnpGbMemoryGeneration(memory) != 1u) {
        fprintf(stderr, "corrupt replacement changed database generation\n");
        goto cleanup;
    }

    /* A subsequent valid replacement must be hot-reloaded atomically. */
    Sleep(1100);
    if (!CopyFileA(argv[2], argv[1], FALSE)) {
        fprintf(stderr, "cannot stage second valid database: %lu\n", GetLastError());
        goto cleanup;
    }
    if (!wait_for_generation(memory, 2u)) {
        fprintf(stderr, "valid replacement was not hot-reloaded\n");
        goto cleanup;
    }

    InterlockedExchange(&readers.Stop, 1);
    for (i = 0; i < 4u; ++i) {
        if (threads[i]) {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
            threads[i] = NULL;
        }
    }
    if (InterlockedCompareExchange(&readers.Failures, 0, 0) != 0) {
        fprintf(stderr, "concurrent stats readers observed invalid snapshot\n");
        goto cleanup;
    }

    if (WdnpGbMemoryGeneration(memory) != 2u) {
        fprintf(stderr, "unexpected generation after valid reload\n");
        goto cleanup;
    }

    result = 0;
    printf("Pattern Memory runtime validation: PASS (startup, shadow, fail-closed reload, hot reload, concurrent readers)\n");

cleanup:
    InterlockedExchange(&readers.Stop, 1);
    for (i = 0; i < 4u; ++i) {
        if (threads[i]) {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
        }
    }
    if (json) HeapFree(GetProcessHeap(), 0, json);
    if (memory) WdnpGbMemoryStop(memory);
    DeleteFileA(argv[1]);
    return result;
}
