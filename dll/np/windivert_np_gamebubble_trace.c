/*
 * GameBubble traffic trace recorder.
 * The producer is serialized by WDNP_GAMEBUBBLE.Lock. It only copies a
 * fixed-size metadata record into a preallocated ring; file I/O is worker-only.
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "windivert_np_gamebubble_trace.h"
#include "config/windivert_control_center.h"

#define GBTR_MAGIC 0x52544247u /* GBTR */
#define GBTR_VERSION 1u
#define GBTR_RING_CAP 65536u
#define GBTR_FILE_CAP (64ULL * 1024ULL * 1024ULL)
#define GBTR_DIR_CAP  (256ULL * 1024ULL * 1024ULL)
#define GBTR_FOOTER_MAGIC 0x46544247u /* GBTF */

static volatile LONG g_gbtr_start_error = ERROR_SUCCESS;
static char g_gbtr_start_stage[96] = "not-attempted";
static WCHAR g_gbtr_start_directory[MAX_PATH];
static WCHAR g_gbtr_last_path[MAX_PATH];
static volatile LONG g_gbtr_last_enabled;
static volatile LONG64 g_gbtr_last_written;
static volatile LONG64 g_gbtr_last_dropped;
static volatile LONG64 g_gbtr_last_bytes;
static volatile LONG g_gbtr_last_write_error;

#pragma pack(push, 1)
typedef struct _GBTR_HEADER {
    UINT32 Magic;
    UINT16 Version;
    UINT16 HeaderBytes;
    UINT32 RecordBytes;
    UINT32 Flags;
    UINT64 ReservedSalt; /* always zero; session hash key is memory-only */
    UINT64 Reserved;
} GBTR_HEADER;
typedef struct _GBTR_RECORD {
    UINT64 TimestampUs;
    UINT32 FlowId;
    UINT32 PacketSize;
    UINT8 Direction; /* 0 OUT, 1 IN */
    UINT8 Protocol;  /* IP protocol number */
    UINT16 Reserved;
} GBTR_RECORD;
typedef struct _GBTR_FOOTER {
    UINT32 Magic;
    UINT32 Bytes;
    UINT64 RecordsWritten;
    UINT64 RecordsDropped;
} GBTR_FOOTER;
typedef struct _GBTR_BASELINE_RECORD {
    UINT64 TimestampUs;
    UINT32 FlowId;
    UINT64 DeadlineUs;
    UINT8 Direction;
    UINT8 Logic;
    UINT16 Reserved;
} GBTR_BASELINE_RECORD;
#pragma pack(pop)

typedef struct _GBTR_FILE_INFO {
    WCHAR Path[MAX_PATH];
    FILETIME WriteTime;
    UINT64 Bytes;
} GBTR_FILE_INFO;

struct _WDNP_GB_TRACE {
    HANDLE File;
    HANDLE Thread;
    HANDLE WakeEvent;
    HANDLE ReadyEvent;
    HANDLE BaselineFile;
    HANDLE BaselineThread;
    HANDLE BaselineWakeEvent;
    HANDLE BaselineReadyEvent;
    volatile LONG BaselineStartStatus;
    volatile LONG BaselineFull;
    volatile LONG BaselineStop;
    volatile LONG BaselineProducers;
    volatile LONG64 BaselineHead;
    volatile LONG64 BaselineTail;
    volatile LONG64 BaselineWritten;
    volatile LONG64 BaselineDropped;
    volatile LONG64 BaselineFileBytes;
    volatile LONG StartStatus;
    volatile LONG Stop;
    volatile LONG Full;
    volatile LONG LastWriteError;
    volatile LONG Producers;
    volatile LONG64 Head;
    volatile LONG64 Tail;
    volatile LONG64 Written;
    volatile LONG64 Dropped;
    volatile LONG64 FileBytes;
    UINT64 Salt;
    UINT32 RingCapacity;
    GBTR_RECORD *Ring;
    GBTR_BASELINE_RECORD *BaselineRing;
    char SessionId[MAX_PATH];
    WCHAR Directory[MAX_PATH];
    WCHAR FilePath[MAX_PATH];
    WCHAR BaselinePath[MAX_PATH];
};

static UINT64 gbtr_now_salt(void)
{
    LARGE_INTEGER qpc;
    UINT64 v;
    QueryPerformanceCounter(&qpc);
    v = (UINT64)qpc.QuadPart ^ GetTickCount64() ^
        ((UINT64)GetCurrentProcessId() << 32) ^ (UINT64)(ULONG_PTR)&qpc;
    v ^= v >> 30; v *= 0xbf58476d1ce4e5b9ULL;
    v ^= v >> 27; v *= 0x94d049bb133111ebULL;
    v ^= v >> 31;
    return v ? v : 0x9e3779b97f4a7c15ULL;
}

static BOOL gbtr_make_directory(const WCHAR *path)
{
    WCHAR tmp[MAX_PATH];
    SIZE_T i, n;
    DWORD attributes;
    if (!path || !path[0]) return FALSE;
    n = wcslen(path);
    if (n >= MAX_PATH) return FALSE;
    wcscpy_s(tmp, MAX_PATH, path);
    for (i = 3; i < n; ++i) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            WCHAR c = tmp[i];
            tmp[i] = L'\0';
            if (tmp[0] && !CreateDirectoryW(tmp, NULL) &&
                GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
            if (tmp[0]) {
                attributes = GetFileAttributesW(tmp);
                if (attributes == INVALID_FILE_ATTRIBUTES ||
                    (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                    SetLastError(ERROR_DIRECTORY);
                    return FALSE;
                }
            }
            tmp[i] = c;
        }
    }
    if (!CreateDirectoryW(tmp, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    attributes = GetFileAttributesW(tmp);
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        SetLastError(ERROR_DIRECTORY);
        return FALSE;
    }
    return TRUE;
}

static BOOL gbtr_resolve_directory(const WDNP_CFG_GAME_BUBBLE *cfg,
                                   WCHAR out[MAX_PATH])
{
    WCHAR expanded[MAX_PATH];
    DWORD n;
    if (cfg && cfg->TrafficTraceDirectory[0]) {
        n = ExpandEnvironmentStringsA(cfg->TrafficTraceDirectory, NULL, 0);
        if (n == 0 || n > MAX_PATH) return FALSE;
        {
            char ansi[MAX_PATH];
            if (ExpandEnvironmentStringsA(cfg->TrafficTraceDirectory, ansi,
                                           MAX_PATH) == 0) return FALSE;
            if (MultiByteToWideChar(CP_ACP, 0, ansi, -1, expanded,
                                    MAX_PATH) == 0) return FALSE;
        }
    } else if (cfg && cfg->PatternMemoryDatabasePath[0]) {
        /* When the caller explicitly chooses the GBPM location but leaves
         * TrafficTraceDirectory blank, keep raw captures beside that DB.
         * This avoids depending on LOCALAPPDATA in Gateway/service contexts. */
        char ansi[MAX_PATH];
        WCHAR *last;
        n = ExpandEnvironmentStringsA(cfg->PatternMemoryDatabasePath, NULL, 0);
        if (n == 0 || n > MAX_PATH) return FALSE;
        if (ExpandEnvironmentStringsA(cfg->PatternMemoryDatabasePath, ansi,
                                      MAX_PATH) == 0) return FALSE;
        if (MultiByteToWideChar(CP_ACP, 0, ansi, -1, expanded,
                                MAX_PATH) == 0) return FALSE;
        n = GetFullPathNameW(expanded, MAX_PATH, out, NULL);
        if (n == 0 || n >= MAX_PATH) return FALSE;
        last = wcsrchr(out, L'\\');
        if (!last) last = wcsrchr(out, L'/');
        if (!last) return FALSE;
        *last = L'\0';
        if (!out[0]) return FALSE;
        return gbtr_make_directory(out);
    } else {
        WCHAR local[MAX_PATH];
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            SetLastError(ERROR_ENVVAR_NOT_FOUND);
            return FALSE;
        }
        if (_snwprintf_s(expanded, MAX_PATH, _TRUNCATE,
                         L"%s\\NP\\GameBubble", local) < 0) return FALSE;
    }
    if (wcslen(expanded) >= MAX_PATH) return FALSE;
    {
        WCHAR absolute[MAX_PATH];
        DWORD full_length = GetFullPathNameW(expanded, MAX_PATH, absolute, NULL);
        if (full_length == 0 || full_length >= MAX_PATH) return FALSE;
        if (wcslen(absolute) > MAX_PATH - 64u) return FALSE;
        wcscpy_s(out, MAX_PATH, absolute);
    }
    return gbtr_make_directory(out);
}

static int gbtr_compare_oldest(const void *a, const void *b)
{
    const GBTR_FILE_INFO *x = (const GBTR_FILE_INFO *)a;
    const GBTR_FILE_INFO *y = (const GBTR_FILE_INFO *)b;
    LONG c = CompareFileTime(&x->WriteTime, &y->WriteTime);
    return c;
}

static UINT64 gbtr_prune_folder(const WCHAR *directory, UINT64 required)
{
    WCHAR pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE find;
    GBTR_FILE_INFO *items = NULL;
    UINT32 count = 0, cap = 0, i;
    UINT64 total = 0, freed = 0;
    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE, L"%s\\traffic-trace-*.*",
                     directory) < 0) return 0;
    /* Ensure the capture directory still exists before enumerating it.
     * A missing/empty directory is a normal first-run condition. */
    {
        DWORD attributes = GetFileAttributesW(directory);
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            if (!gbtr_make_directory(directory)) return ~(UINT64)0;
        }
    }
    find = FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return 0;
        /* Retry once if an external cleanup raced the directory check. */
        if (error == ERROR_PATH_NOT_FOUND && gbtr_make_directory(directory)) {
            find = FindFirstFileW(pattern, &fd);
            if (find == INVALID_HANDLE_VALUE &&
                GetLastError() == ERROR_FILE_NOT_FOUND) return 0;
        }
        if (find == INVALID_HANDLE_VALUE) return ~(UINT64)0;
    }
    do {
        GBTR_FILE_INFO item;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        ZeroMemory(&item, sizeof(item));
        if (_snwprintf_s(item.Path, MAX_PATH, _TRUNCATE, L"%s\\%s",
                         directory, fd.cFileName) < 0) {
            FindClose(find);
            if (items) HeapFree(GetProcessHeap(), 0, items);
            return ~(UINT64)0;
        }
        item.WriteTime = fd.ftCreationTime;
        item.Bytes = ((UINT64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        total += item.Bytes;
        if (count == cap) {
            UINT32 next = cap ? cap * 2u : 16u;
            GBTR_FILE_INFO *grown = items ?
                (GBTR_FILE_INFO *)HeapReAlloc(GetProcessHeap(),
                    HEAP_ZERO_MEMORY, items, (SIZE_T)next * sizeof(*items)) :
                (GBTR_FILE_INFO *)HeapAlloc(GetProcessHeap(),
                    HEAP_ZERO_MEMORY, (SIZE_T)next * sizeof(*items));
            if (!grown) {
                FindClose(find);
                if (items) HeapFree(GetProcessHeap(), 0, items);
                return ~(UINT64)0;
            }
            items = grown; cap = next;
        }
        items[count++] = item;
    } while (FindNextFileW(find, &fd));
    {
        DWORD find_error = GetLastError();
        FindClose(find);
        if (find_error != ERROR_NO_MORE_FILES) {
            if (items) HeapFree(GetProcessHeap(), 0, items);
            return ~(UINT64)0;
        }
    }
    if (count > 1u) qsort(items, count, sizeof(*items), gbtr_compare_oldest);
    for (i = 0; i < count && (total + required > GBTR_DIR_CAP); ++i) {
        if (DeleteFileW(items[i].Path)) {
            total -= items[i].Bytes;
            freed += items[i].Bytes;
        }
    }
    if (items) HeapFree(GetProcessHeap(), 0, items);
    if (total + required > GBTR_DIR_CAP) return ~(UINT64)0;
    return freed;
}

static BOOL gbtr_create_unique_file(WDNP_GB_TRACE *t)
{
    SYSTEMTIME st;
    WCHAR candidate[MAX_PATH];
    UINT32 suffix;
    GetLocalTime(&st);
    for (suffix = 0; suffix < 10000u; ++suffix) {
        int path_length;
        if (suffix == 0) {
            path_length = _snwprintf_s(candidate, MAX_PATH, _TRUNCATE,
                L"%ls\\traffic-trace-%04u%02u%02u-%02u%02u%02u.bin",
                t->Directory, st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond);
        } else {
            path_length = _snwprintf_s(candidate, MAX_PATH, _TRUNCATE,
                L"%ls\\traffic-trace-%04u%02u%02u-%02u%02u%02u-%u.bin",
                t->Directory, st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, suffix);
        }
        if (path_length < 0) {
            SetLastError(ERROR_BUFFER_OVERFLOW);
            return FALSE;
        }
        /* Preserve the attempted path even when CreateFileW fails. The
         * status reporter can now distinguish a bad parent from a bad name. */
        wcscpy_s(g_gbtr_last_path, MAX_PATH, candidate);
        t->File = CreateFileW(candidate, GENERIC_WRITE, FILE_SHARE_READ,
            NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            NULL);
        if (t->File == INVALID_HANDLE_VALUE &&
            GetLastError() == ERROR_PATH_NOT_FOUND) {
            /* The directory may have been removed between resolution and
             * file creation (e.g. concurrent cleanup). Recreate and retry once. */
            if (gbtr_make_directory(t->Directory))
                t->File = CreateFileW(candidate, GENERIC_WRITE, FILE_SHARE_READ,
                    NULL, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        }
        if (t->File != INVALID_HANDLE_VALUE) {
            wcscpy_s(t->FilePath, MAX_PATH, candidate);
            return TRUE;
        }
        {
            DWORD error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
                return FALSE;
        }
    }
    return FALSE;
}

static BOOL gbtr_write_all(HANDLE file, const void *data, DWORD bytes)
{
    const BYTE *p = (const BYTE *)data;
    while (bytes) {
        DWORD written = 0;
        if (!WriteFile(file, p, bytes, &written, NULL) || written == 0)
            return FALSE;
        p += written; bytes -= written;
    }
    return TRUE;
}
static BOOL gbtr_create_baseline_file(WDNP_GB_TRACE *t)
{
    WCHAR *dot;
    const WCHAR *base;
    if (!t || !t->FilePath[0]) return FALSE;
    wcscpy_s(t->BaselinePath, MAX_PATH, t->FilePath);
    dot = wcsrchr(t->BaselinePath, L'.');
    if (!dot) return FALSE;
    *dot = L'\0';
    if (_snwprintf_s(t->BaselinePath + wcslen(t->BaselinePath),
            MAX_PATH - wcslen(t->BaselinePath), _TRUNCATE,
            L"-baseline.csv") < 0)
        return FALSE;
    t->BaselineFile = CreateFileW(t->BaselinePath, GENERIC_WRITE,
        FILE_SHARE_READ, NULL, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (t->BaselineFile == INVALID_HANDLE_VALUE) return FALSE;
    base = wcsrchr(t->FilePath, L'\\');
    base = base ? base + 1 : t->FilePath;
    if (WideCharToMultiByte(CP_UTF8, 0, base, -1, t->SessionId,
            MAX_PATH, NULL, NULL) == 0) {
        CloseHandle(t->BaselineFile);
        t->BaselineFile = INVALID_HANDLE_VALUE;
        DeleteFileW(t->BaselinePath);
        return FALSE;
    }
    return TRUE;
}

static DWORD WINAPI gbtr_baseline_writer_thread(LPVOID context)
{
    WDNP_GB_TRACE *t = (WDNP_GB_TRACE *)context;
    GBTR_BASELINE_RECORD batch[256];
    char output[256 * 384];
    static const char csv_header[] =
        "session_id,flow_id,direction,logic,timestamp_us,baseline_deadline_us\r\n";
    if (!gbtr_write_all(t->BaselineFile, csv_header,
                        (DWORD)(sizeof(csv_header) - 1u))) {
        InterlockedExchange(&t->BaselineStartStatus, -1);
        SetEvent(t->BaselineReadyEvent);
        return 1;
    }
    InterlockedExchange64(&t->BaselineFileBytes, sizeof(csv_header) - 1u);
    InterlockedExchange(&t->BaselineStartStatus, 1);
    SetEvent(t->BaselineReadyEvent);

    for (;;) {
        LONG64 tail = InterlockedCompareExchange64(&t->BaselineTail, 0, 0);
        LONG64 head = InterlockedCompareExchange64(&t->BaselineHead, 0, 0);
        UINT32 n = 0, i;
        SIZE_T used = 0;
        while (tail < head && n < (UINT32)(sizeof(batch) / sizeof(batch[0]))) {
            batch[n++] = t->BaselineRing[(UINT64)tail % GBTR_RING_CAP];
            ++tail;
        }
        if (n) {
            if (InterlockedCompareExchange(&t->BaselineFull, 0, 0) == 0) {
                for (i = 0; i < n; ++i) {
                    int k = _snprintf_s(output + used, sizeof(output) - used,
                        _TRUNCATE, "%s,%08x,%s,%u,%llu,",
                        t->SessionId, batch[i].FlowId,
                        batch[i].Direction ? "IN" : "OUT",
                        (unsigned)batch[i].Logic,
                        (unsigned long long)batch[i].TimestampUs);
                    if (k < 0) { used = 0; break; }
                    used += (SIZE_T)k;
                    if (batch[i].DeadlineUs != 0u) {
                        k = _snprintf_s(output + used, sizeof(output) - used,
                            _TRUNCATE, "%llu",
                            (unsigned long long)batch[i].DeadlineUs);
                        if (k < 0) { used = 0; break; }
                        used += (SIZE_T)k;
                    }
                    if (used + 2u >= sizeof(output)) { used = 0; break; }
                    output[used++] = '\r';
                    output[used++] = '\n';
                }
                if (used != 0u) {
                    UINT64 current = (UINT64)InterlockedCompareExchange64(
                        &t->BaselineFileBytes, 0, 0);
                    if (current + used + 160u > GBTR_FILE_CAP ||
                        !gbtr_write_all(t->BaselineFile, output, (DWORD)used)) {
                        InterlockedExchange(&t->BaselineFull, 1);
                        InterlockedExchangeAdd64(&t->BaselineDropped, (LONG64)n);
                    } else {
                        InterlockedExchangeAdd64(&t->BaselineWritten, n);
                        InterlockedExchangeAdd64(&t->BaselineFileBytes, (LONG64)used);
                    }
                } else {
                    InterlockedExchange(&t->BaselineFull, 1);
                    InterlockedExchangeAdd64(&t->BaselineDropped, (LONG64)n);
                }
            } else {
                InterlockedExchangeAdd64(&t->BaselineDropped, (LONG64)n);
            }
            InterlockedExchange64(&t->BaselineTail, tail);
            continue;
        }
        if (InterlockedCompareExchange(&t->BaselineStop, 0, 0) != 0) {
            if (InterlockedCompareExchange(&t->BaselineProducers, 0, 0) != 0) {
                Sleep(0);
                continue;
            }
            head = InterlockedCompareExchange64(&t->BaselineHead, 0, 0);
            tail = InterlockedCompareExchange64(&t->BaselineTail, 0, 0);
            if (tail < head) continue;
            break;
        }
        WaitForSingleObject(t->BaselineWakeEvent, 250);
        ResetEvent(t->BaselineWakeEvent);
    }
    {
        char footer[160];
        int length = _snprintf_s(footer, sizeof(footer), _TRUNCATE,
            "#GBPM_BASELINE_FOOTER,%llu,%llu\r\n",
            (unsigned long long)InterlockedCompareExchange64(&t->BaselineWritten, 0, 0),
            (unsigned long long)InterlockedCompareExchange64(&t->BaselineDropped, 0, 0));
        if (length > 0 && gbtr_write_all(t->BaselineFile, footer, (DWORD)length))
            InterlockedExchangeAdd64(&t->BaselineFileBytes, (LONG64)length);
    }
    FlushFileBuffers(t->BaselineFile);
    return 0;
}


static DWORD WINAPI gbtr_writer_thread(LPVOID context)
{
    WDNP_GB_TRACE *t = (WDNP_GB_TRACE *)context;
    GBTR_RECORD batch[1024];
    GBTR_HEADER header;
    ZeroMemory(&header, sizeof(header));
    header.Magic = GBTR_MAGIC;
    header.Version = GBTR_VERSION;
    header.HeaderBytes = sizeof(header);
    header.RecordBytes = sizeof(GBTR_RECORD);
    header.ReservedSalt = 0;
    if (!gbtr_write_all(t->File, &header, sizeof(header))) {
        InterlockedExchange(&t->Full, 1);
        InterlockedExchange(&t->Stop, 1);
        InterlockedExchange(&t->StartStatus, -1);
        SetEvent(t->ReadyEvent);
        return 1;
    }
    InterlockedExchange64(&t->FileBytes, sizeof(header));
    InterlockedExchange(&t->StartStatus, 1);
    SetEvent(t->ReadyEvent);

    for (;;) {
        LONG64 tail = InterlockedCompareExchange64(&t->Tail, 0, 0);
        LONG64 head = InterlockedCompareExchange64(&t->Head, 0, 0);
        UINT32 n = 0;
        while (tail < head && n < (UINT32)(sizeof(batch)/sizeof(batch[0]))) {
            batch[n++] = t->Ring[(UINT64)tail % t->RingCapacity];
            ++tail;
        }
        if (n) {
            UINT64 bytes = (UINT64)n * sizeof(GBTR_RECORD);
            UINT64 current = (UINT64)InterlockedCompareExchange64(&t->FileBytes,0,0);
            if (current + bytes + sizeof(GBTR_FOOTER) > GBTR_FILE_CAP) {
                InterlockedExchange(&t->Full, 1);
                while (InterlockedCompareExchange(&t->Producers, 0, 0) != 0)
                    Sleep(0);
                head = InterlockedCompareExchange64(&t->Head, 0, 0);
                InterlockedExchangeAdd64(&t->Dropped, (LONG64)n + (LONG64)(head-tail));
                InterlockedExchange64(&t->Tail, head);
                /* Keep the worker alive so the footer can include every
                 * subsequent packet dropped while capture is sealed. */
                continue;
            }
            if (!gbtr_write_all(t->File, batch, (DWORD)bytes)) {
                DWORD write_error = GetLastError();
                InterlockedExchange(&t->LastWriteError,
                    (LONG)(write_error ? write_error : ERROR_WRITE_FAULT));
                InterlockedExchange(&t->Full, 1);
                while (InterlockedCompareExchange(&t->Producers, 0, 0) != 0)
                    Sleep(0);
                head = InterlockedCompareExchange64(&t->Head, 0, 0);
                InterlockedExchangeAdd64(&t->Dropped, (LONG64)n + (LONG64)(head-tail));
                InterlockedExchange64(&t->Tail, head);
                /* Stop is deferred until GameBubble shutdown so the final
                 * footer includes all drop counts accumulated after I/O fails. */
                continue;
            }
            InterlockedExchange64(&t->Tail, tail);
            InterlockedExchangeAdd64(&t->Written, n);
            InterlockedExchangeAdd64(&t->FileBytes, (LONG64)bytes);
            continue;
        }
        if (InterlockedCompareExchange(&t->Stop, 0, 0) != 0) {
            if (InterlockedCompareExchange(&t->Producers, 0, 0) != 0) {
                Sleep(0);
                continue;
            }
            head = InterlockedCompareExchange64(&t->Head, 0, 0);
            tail = InterlockedCompareExchange64(&t->Tail, 0, 0);
            if (tail < head) continue;
            break;
        }
        WaitForSingleObject(t->WakeEvent, 250);
        ResetEvent(t->WakeEvent);
    }
    {
        GBTR_FOOTER footer;
        footer.Magic = GBTR_FOOTER_MAGIC;
        footer.Bytes = sizeof(footer);
        footer.RecordsWritten = (UINT64)InterlockedCompareExchange64(&t->Written,0,0);
        footer.RecordsDropped = (UINT64)InterlockedCompareExchange64(&t->Dropped,0,0);
        if (gbtr_write_all(t->File, &footer, sizeof(footer))) {
            InterlockedExchangeAdd64(&t->FileBytes, sizeof(footer));
        } else {
            DWORD write_error = GetLastError();
            InterlockedExchange(&t->LastWriteError,
                (LONG)(write_error ? write_error : ERROR_WRITE_FAULT));
        }
        if (!FlushFileBuffers(t->File)) {
            DWORD flush_error = GetLastError();
            if (InterlockedCompareExchange(&t->LastWriteError, 0, 0) == 0)
                InterlockedExchange(&t->LastWriteError,
                    (LONG)(flush_error ? flush_error : ERROR_WRITE_FAULT));
        }
    }
    return 0;
}

WDNP_GB_TRACE *WdnpGbTraceStart(const WDNP_CFG_GAME_BUBBLE *cfg)
{
    WDNP_GB_TRACE *t;
    const char *failure_stage = "allocate";
    InterlockedExchange(&g_gbtr_start_error, ERROR_SUCCESS);
    strcpy_s(g_gbtr_start_stage, sizeof(g_gbtr_start_stage), "not-attempted");
    g_gbtr_start_directory[0] = L'\0';
    InterlockedExchange(&g_gbtr_last_enabled, 0);
    InterlockedExchange64(&g_gbtr_last_written, 0);
    InterlockedExchange64(&g_gbtr_last_dropped, 0);
    InterlockedExchange64(&g_gbtr_last_bytes, 0);
    InterlockedExchange(&g_gbtr_last_write_error, ERROR_SUCCESS);
    g_gbtr_last_path[0] = L'\0';
    if (!cfg || !cfg->TrafficTraceEnabled) return NULL;
    t = (WDNP_GB_TRACE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*t));
    if (!t) {
        InterlockedExchange(&g_gbtr_start_error, ERROR_NOT_ENOUGH_MEMORY);
        strcpy_s(g_gbtr_start_stage, sizeof(g_gbtr_start_stage), "allocate-trace-state");
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    t->File = INVALID_HANDLE_VALUE;
    t->BaselineFile = INVALID_HANDLE_VALUE;
    t->RingCapacity = GBTR_RING_CAP;
    t->Ring = (GBTR_RECORD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)t->RingCapacity * sizeof(GBTR_RECORD));
    t->WakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    t->ReadyEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    /* Baseline sidecar is optional; its own ring/thread never blocks packet capture. */
    t->BaselineRing = (GBTR_BASELINE_RECORD *)HeapAlloc(GetProcessHeap(),
        HEAP_ZERO_MEMORY, (SIZE_T)GBTR_RING_CAP * sizeof(GBTR_BASELINE_RECORD));
    t->BaselineWakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    t->BaselineReadyEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    t->Salt = gbtr_now_salt();
    failure_stage = "allocate-ring-events-or-resolve-directory";
    if (!t->Ring || !t->WakeEvent || !t->ReadyEvent ||
        !gbtr_resolve_directory(cfg, t->Directory)) goto fail;
    /* Create the capture file before housekeeping.  Trace creation must not
     * depend on directory enumeration or deletion of older trace files. */
    failure_stage = "create-trace-file";
    if (!gbtr_create_unique_file(t)) goto fail;
    /* Pruning remains best-effort.  The writer still enforces the per-file cap. */
    failure_stage = "prune-trace-folder";
    {
        UINT64 pruned = gbtr_prune_folder(t->Directory, 2ULL * GBTR_FILE_CAP);
        if (pruned == ~(UINT64)0) {
            DWORD prune_error = GetLastError();
            WdxControlLogAt(CC_LOG_ERROR,
                "[GameBubble Trace] prune failed; keeping new trace file and continuing startup directory='%ls' error=%lu.\n",
                t->Directory, (unsigned long)prune_error);
        }
    }
    failure_stage = "create-writer-thread";
    t->Thread = CreateThread(NULL, 0, gbtr_writer_thread, t, 0, NULL);
    if (!t->Thread) goto fail;
    SetThreadPriority(t->Thread, THREAD_PRIORITY_BELOW_NORMAL);
    failure_stage = "wait-for-writer-ready";
    if (WaitForSingleObject(t->ReadyEvent, 5000) != WAIT_OBJECT_0 ||
        InterlockedCompareExchange(&t->StartStatus, 0, 0) != 1)
        goto fail;
    if (t->BaselineRing && t->BaselineWakeEvent && t->BaselineReadyEvent &&
        gbtr_create_baseline_file(t)) {
        t->BaselineThread = CreateThread(NULL, 0,
            gbtr_baseline_writer_thread, t, 0, NULL);
        if (t->BaselineThread) {
            SetThreadPriority(t->BaselineThread, THREAD_PRIORITY_BELOW_NORMAL);
            if (WaitForSingleObject(t->BaselineReadyEvent, 5000) != WAIT_OBJECT_0 ||
                InterlockedCompareExchange(&t->BaselineStartStatus, 0, 0) != 1) {
                InterlockedExchange(&t->BaselineStop, 1);
                SetEvent(t->BaselineWakeEvent);
                WaitForSingleObject(t->BaselineThread, INFINITE);
                CloseHandle(t->BaselineThread);
                t->BaselineThread = NULL;
                CloseHandle(t->BaselineFile);
                t->BaselineFile = INVALID_HANDLE_VALUE;
                DeleteFileW(t->BaselinePath);
            }
        } else {
            CloseHandle(t->BaselineFile);
            t->BaselineFile = INVALID_HANDLE_VALUE;
            DeleteFileW(t->BaselinePath);
        }
    }
    strcpy_s(g_gbtr_start_stage, sizeof(g_gbtr_start_stage), "started");
    wcscpy_s(g_gbtr_start_directory, MAX_PATH, t->Directory);
    wcscpy_s(g_gbtr_last_path, MAX_PATH, t->FilePath);
    InterlockedExchange(&g_gbtr_start_error, ERROR_SUCCESS);
    WdxControlLogAt(CC_LOG_INFO,
        "GameBubble trace enabled: output=%ls ring_records=%u file_cap_mb=64 folder_cap_mb=256\n",
        t->FilePath, (unsigned)t->RingCapacity);
    return t;
fail:
    {
        DWORD error = GetLastError();
        InterlockedExchange(&g_gbtr_start_error,
            (LONG)(error ? error : ERROR_GEN_FAILURE));
        strncpy_s(g_gbtr_start_stage, sizeof(g_gbtr_start_stage),
                  failure_stage, _TRUNCATE);
        if (t->Directory[0])
            wcscpy_s(g_gbtr_start_directory, MAX_PATH, t->Directory);
        WdxControlLogAt(CC_LOG_ERROR,
            "[GameBubble Trace] startup failed stage=%s error=%lu directory='%ls' file='%ls'; partial trace is retained for diagnosis/recovery.\n",
            failure_stage, (unsigned long)error, t->Directory, t->FilePath);
        SetLastError(error);
    }
    InterlockedExchange(&t->Stop, 1);
    InterlockedExchange(&t->BaselineStop, 1);
    if (t->WakeEvent) SetEvent(t->WakeEvent);
    if (t->BaselineWakeEvent) SetEvent(t->BaselineWakeEvent);
    if (t->Thread) { WaitForSingleObject(t->Thread,INFINITE); CloseHandle(t->Thread); }
    if (t->BaselineThread) { WaitForSingleObject(t->BaselineThread,INFINITE); CloseHandle(t->BaselineThread); }
    if (t->File != INVALID_HANDLE_VALUE) {
        /* Keep partial GBTR output: deleting it hid startup failures and
         * destroyed any header/records already written. */
        CloseHandle(t->File);
        t->File = INVALID_HANDLE_VALUE;
    }
    if (t->BaselineFile != INVALID_HANDLE_VALUE) {
        CloseHandle(t->BaselineFile);
        if (t->BaselinePath[0]) DeleteFileW(t->BaselinePath);
    }
    if (t->WakeEvent) CloseHandle(t->WakeEvent);
    if (t->ReadyEvent) CloseHandle(t->ReadyEvent);
    if (t->BaselineWakeEvent) CloseHandle(t->BaselineWakeEvent);
    if (t->BaselineReadyEvent) CloseHandle(t->BaselineReadyEvent);
    if (t->Ring) HeapFree(GetProcessHeap(),0,t->Ring);
    if (t->BaselineRing) HeapFree(GetProcessHeap(),0,t->BaselineRing);
    HeapFree(GetProcessHeap(),0,t);
    return NULL;
}

static UINT32 gbtr_flow_id(const WDNP_GB_TRACE *t, const WDNP_FLOW_KEY *key)
{
    UINT64 h = 1469598103934665603ULL ^ t->Salt;
    UINT32 i;
#define GBTR_MIX(v) do { UINT64 _x=(UINT64)(v); h^=_x; h*=1099511628211ULL; h^=h>>32; } while(0)
    if (!key) return 0;
    GBTR_MIX(key->Family); GBTR_MIX(key->Protocol);
    GBTR_MIX(key->SrcPort); GBTR_MIX(key->DstPort);
    for (i=0;i<4u;i++) { GBTR_MIX(key->SrcIP[i]); GBTR_MIX(key->DstIP[i]); }
#undef GBTR_MIX
    return (UINT32)(h ^ (h >> 32));
}

VOID WdnpGbTraceRecord(WDNP_GB_TRACE *t, const WDNP_FLOW_KEY *key,
                       UINT8 direction, UINT32 packet_size, UINT64 timestamp_us)
{
    LONG64 head, tail;
    GBTR_RECORD *r;
    if (!t || !key || direction > 1u || timestamp_us == 0) return;
    InterlockedIncrement(&t->Producers);
    if (InterlockedCompareExchange(&t->Full,0,0) != 0) {
        InterlockedIncrement64(&t->Dropped);
        InterlockedDecrement(&t->Producers);
        return;
    }
    if (InterlockedCompareExchange(&t->Stop,0,0) != 0) {
        InterlockedDecrement(&t->Producers);
        return;
    }
    head = InterlockedCompareExchange64(&t->Head,0,0);
    tail = InterlockedCompareExchange64(&t->Tail,0,0);
    if ((UINT64)(head-tail) >= t->RingCapacity) {
        InterlockedIncrement64(&t->Dropped);
        InterlockedDecrement(&t->Producers);
        return;
    }
    r = &t->Ring[(UINT64)head % t->RingCapacity];
    r->TimestampUs = timestamp_us;
    r->FlowId = gbtr_flow_id(t,key);
    r->PacketSize = packet_size;
    r->Direction = direction;
    r->Protocol = key->Protocol;
    r->Reserved = 0;
    MemoryBarrier();
    InterlockedExchange64(&t->Head,head+1);
    if (head == tail) SetEvent(t->WakeEvent);
    InterlockedDecrement(&t->Producers);
}

VOID WdnpGbTraceRecordBaseline(WDNP_GB_TRACE *t,
                               const WDNP_FLOW_KEY *key,
                               UINT8 direction, UINT32 logic,
                               UINT64 timestamp_us,
                               UINT64 baseline_deadline_us)
{
    LONG64 head, tail;
    GBTR_BASELINE_RECORD *record;
    if (!t || !t->BaselineThread || !key || direction > 1u ||
        logic > 3u || timestamp_us == 0u)
        return;
    InterlockedIncrement(&t->BaselineProducers);
    if (InterlockedCompareExchange(&t->BaselineFull, 0, 0) != 0 ||
        InterlockedCompareExchange(&t->BaselineStop, 0, 0) != 0 ||
        InterlockedCompareExchange(&t->Stop, 0, 0) != 0) {
        InterlockedIncrement64(&t->BaselineDropped);
        InterlockedDecrement(&t->BaselineProducers);
        return;
    }
    head = InterlockedCompareExchange64(&t->BaselineHead, 0, 0);
    tail = InterlockedCompareExchange64(&t->BaselineTail, 0, 0);
    if ((UINT64)(head - tail) >= GBTR_RING_CAP) {
        InterlockedIncrement64(&t->BaselineDropped);
        InterlockedDecrement(&t->BaselineProducers);
        return;
    }
    record = &t->BaselineRing[(UINT64)head % GBTR_RING_CAP];
    record->TimestampUs = timestamp_us;
    record->FlowId = gbtr_flow_id(t, key);
    record->DeadlineUs = baseline_deadline_us;
    record->Direction = direction;
    record->Logic = (UINT8)logic;
    record->Reserved = 0;
    MemoryBarrier();
    InterlockedExchange64(&t->BaselineHead, head + 1);
    if (head == tail) SetEvent(t->BaselineWakeEvent);
    InterlockedDecrement(&t->BaselineProducers);
}

VOID WdnpGbTraceStop(WDNP_GB_TRACE *t)
{
    if (!t) return;
    InterlockedExchange(&t->Stop,1);
    InterlockedExchange(&t->BaselineStop,1);
    while (InterlockedCompareExchange(&t->Producers,0,0) != 0 ||
           InterlockedCompareExchange(&t->BaselineProducers,0,0) != 0)
        Sleep(0);
    SetEvent(t->WakeEvent);
    if (t->BaselineWakeEvent) SetEvent(t->BaselineWakeEvent);
    if (t->Thread) { WaitForSingleObject(t->Thread,INFINITE); CloseHandle(t->Thread); }
    if (t->BaselineThread) { WaitForSingleObject(t->BaselineThread,INFINITE); CloseHandle(t->BaselineThread); }
    InterlockedExchange(&g_gbtr_last_enabled, 1);
    InterlockedExchange64(&g_gbtr_last_written,
        InterlockedCompareExchange64(&t->Written, 0, 0));
    InterlockedExchange64(&g_gbtr_last_dropped,
        InterlockedCompareExchange64(&t->Dropped, 0, 0));
    InterlockedExchange64(&g_gbtr_last_bytes,
        InterlockedCompareExchange64(&t->FileBytes, 0, 0));
    InterlockedExchange(&g_gbtr_last_write_error,
        InterlockedCompareExchange(&t->LastWriteError, 0, 0));
    if (t->FilePath[0]) wcscpy_s(g_gbtr_last_path, MAX_PATH, t->FilePath);
    if (t->File != INVALID_HANDLE_VALUE) CloseHandle(t->File);
    if (t->BaselineFile != INVALID_HANDLE_VALUE) CloseHandle(t->BaselineFile);
    if (t->WakeEvent) CloseHandle(t->WakeEvent);
    if (t->ReadyEvent) CloseHandle(t->ReadyEvent);
    if (t->BaselineWakeEvent) CloseHandle(t->BaselineWakeEvent);
    if (t->BaselineReadyEvent) CloseHandle(t->BaselineReadyEvent);
    if (t->Ring) HeapFree(GetProcessHeap(),0,t->Ring);
    if (t->BaselineRing) HeapFree(GetProcessHeap(),0,t->BaselineRing);
    HeapFree(GetProcessHeap(),0,t);
}

DWORD WdnpGbTraceGetStartError(VOID)
{
    return (DWORD)InterlockedCompareExchange(&g_gbtr_start_error, 0, 0);
}

VOID WdnpGbTraceGetStartDiagnostic(char *stage, UINT stage_chars,
                                   WCHAR *directory, UINT directory_chars)
{
    if (stage && stage_chars)
        strncpy_s(stage, stage_chars, g_gbtr_start_stage, _TRUNCATE);
    if (directory && directory_chars) {
        if (g_gbtr_start_directory[0])
            wcscpy_s(directory, directory_chars, g_gbtr_start_directory);
        else
            directory[0] = L'\0';
    }
}

BOOL WdnpGbTraceGetDirectory(const WDNP_GB_TRACE *t, WCHAR *directory, UINT directory_chars)
{
    size_t length;
    if (!t || !directory || directory_chars == 0u || !t->Directory[0]) return FALSE;
    length = wcslen(t->Directory);
    if (length + 1u > directory_chars) return FALSE;
    wcscpy_s(directory, directory_chars, t->Directory);
    return TRUE;
}

DWORD WdnpGbTraceGetLastWriteError(const WDNP_GB_TRACE *t)
{
    return t ? (DWORD)InterlockedCompareExchange(
        (volatile LONG *)&t->LastWriteError, 0, 0) :
        (DWORD)InterlockedCompareExchange(&g_gbtr_last_write_error, 0, 0);
}

BOOL WdnpGbTraceGetPath(const WDNP_GB_TRACE *t, WCHAR *path, UINT path_chars)
{
    const WCHAR *source;
    size_t length;
    if (!path || path_chars == 0) return FALSE;
    source = (t && t->FilePath[0]) ? t->FilePath : g_gbtr_last_path;
    if (!source[0]) return FALSE;
    length = wcslen(source);
    if (length + 1u > path_chars) return FALSE;
    wcscpy_s(path, path_chars, source);
    return TRUE;
}

VOID WdnpGbTraceGetStats(const WDNP_GB_TRACE *t, BOOL *enabled,
                         UINT64 *written, UINT64 *dropped, UINT64 *bytes)
{
    if (enabled) *enabled = t != NULL ||
        InterlockedCompareExchange(&g_gbtr_last_enabled, 0, 0) != 0;
    if (written) *written = t ?
        (UINT64)InterlockedCompareExchange64((volatile LONG64 *)&t->Written,0,0) :
        (UINT64)InterlockedCompareExchange64(&g_gbtr_last_written,0,0);
    if (dropped) *dropped = t ?
        (UINT64)InterlockedCompareExchange64((volatile LONG64 *)&t->Dropped,0,0) :
        (UINT64)InterlockedCompareExchange64(&g_gbtr_last_dropped,0,0);
    if (bytes) *bytes = t ?
        (UINT64)InterlockedCompareExchange64((volatile LONG64 *)&t->FileBytes,0,0) :
        (UINT64)InterlockedCompareExchange64(&g_gbtr_last_bytes,0,0);
}

VOID WdnpGbTraceGetBaselineStats(const WDNP_GB_TRACE *t,
                                 UINT64 *written, UINT64 *dropped,
                                 UINT64 *bytes)
{
    if (written) *written = t ? (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&t->BaselineWritten, 0, 0) : 0;
    if (dropped) *dropped = t ? (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&t->BaselineDropped, 0, 0) : 0;
    if (bytes) *bytes = t ? (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&t->BaselineFileBytes, 0, 0) : 0;
}

#ifdef WDNP_GB_TRACE_TEST_HOOKS
BOOL WdnpGbTraceTestPauseWriters(WDNP_GB_TRACE *t)
{
    if (!t || !t->Thread || !t->BaselineThread) return FALSE;
    if (SuspendThread(t->Thread) == (DWORD)-1) return FALSE;
    if (SuspendThread(t->BaselineThread) == (DWORD)-1) {
        ResumeThread(t->Thread);
        return FALSE;
    }
    return TRUE;
}

VOID WdnpGbTraceTestForceRingFull(WDNP_GB_TRACE *t, BOOL baseline)
{
    if (!t) return;
    if (baseline) {
        InterlockedExchange64(&t->BaselineTail, 0);
        InterlockedExchange64(&t->BaselineHead, (LONG64)GBTR_RING_CAP);
    } else {
        InterlockedExchange64(&t->Tail, 0);
        InterlockedExchange64(&t->Head, (LONG64)t->RingCapacity);
    }
}

BOOL WdnpGbTraceTestResetAndResume(WDNP_GB_TRACE *t)
{
    if (!t || !t->Thread || !t->BaselineThread) return FALSE;
    InterlockedExchange64(&t->Tail, (LONG64)t->RingCapacity);
    InterlockedExchange64(&t->Head, (LONG64)t->RingCapacity);
    InterlockedExchange64(&t->BaselineTail, (LONG64)GBTR_RING_CAP);
    InterlockedExchange64(&t->BaselineHead, (LONG64)GBTR_RING_CAP);
    ResetEvent(t->WakeEvent);
    ResetEvent(t->BaselineWakeEvent);
    if (ResumeThread(t->BaselineThread) == (DWORD)-1) return FALSE;
    if (ResumeThread(t->Thread) == (DWORD)-1) return FALSE;
    return TRUE;
}
#endif

