#define _POSIX_C_SOURCE 200809L
#include "win32-stubs/windows.h"
#include "windivert_np_config.h"
#include "windivert_np_gamebubble_memory.h"
#include "windivert_np_gamebubble_trace.h"

#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static DWORD g_last_error;

DWORD GetLastError(void) { return g_last_error; }
void SetLastError(DWORD error) { g_last_error = error; }

DWORD GetTempPathA(DWORD length, char *buffer)
{
    const char path[] = "/tmp/";
    if (!buffer || length < sizeof(path)) return 0u;
    memcpy(buffer, path, sizeof(path));
    return (DWORD)(sizeof(path) - 1u);
}

UINT GetTempFileNameA(const char *path, const char *prefix, UINT unique, char *buffer)
{
    char pattern[MAX_PATH];
    int fd;
    (void)unique;
    if (!path || !prefix || !buffer ||
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s/%sXXXXXX", path, prefix) < 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0u;
    }
    fd = mkstemp(pattern);
    if (fd < 0) {
        SetLastError((DWORD)errno);
        return 0u;
    }
    close(fd);
    (void)strncpy(buffer, pattern, MAX_PATH - 1u);
    buffer[MAX_PATH - 1u] = '\0';
    return 1u;
}

BOOL CreateDirectoryA(const char *path, void *security)
{
    (void)security;
    if (mkdir(path, 0700) == 0) return TRUE;
    SetLastError((DWORD)errno);
    return FALSE;
}

BOOL DeleteFileA(const char *path)
{
    if (unlink(path) == 0) return TRUE;
    SetLastError((DWORD)errno);
    return FALSE;
}

BOOL RemoveDirectoryA(const char *path)
{
    if (rmdir(path) == 0) return TRUE;
    SetLastError((DWORD)errno);
    return FALSE;
}

int strcpy_s(char *destination, size_t size, const char *source)
{
    size_t length;
    if (!destination || !source || size == 0u) return EINVAL;
    length = strlen(source);
    if (length >= size) {
        destination[0] = '\0';
        return ERANGE;
    }
    memcpy(destination, source, length + 1u);
    return 0;
}

int _snprintf_s(char *buffer, size_t size, size_t count, const char *format, ...)
{
    int written;
    va_list args;
    size_t limit = size;
    if (!buffer || !size || !format) return -1;
    if (count != _TRUNCATE && count < limit) limit = count + 1u;
    va_start(args, format);
    written = vsnprintf(buffer, limit, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= limit) {
        buffer[size - 1u] = '\0';
        return -1;
    }
    return written;
}

UINT GetPrivateProfileIntA(const char *section, const char *key,
                           INT default_value, const char *path)
{
    FILE *file;
    char line[512], current_section[128] = "";
    if (!section || !key || !path || !(file = fopen(path, "r")))
        return (UINT)default_value;
    while (fgets(line, sizeof(line), file)) {
        char *p = line, *end;
        while (isspace((unsigned char)*p)) p++;
        if (*p == '[') {
            char *close = strchr(p, ']');
            if (!close) continue;
            *close = '\0';
            (void)strncpy(current_section, p + 1, sizeof(current_section) - 1u);
            current_section[sizeof(current_section) - 1u] = '\0';
            continue;
        }
        if (strcmp(current_section, section) != 0) continue;
        if (strncmp(p, key, strlen(key)) != 0) continue;
        p += strlen(key);
        while (isspace((unsigned char)*p)) p++;
        if (*p != '=') continue;
        p++;
        while (isspace((unsigned char)*p)) p++;
        errno = 0;
        {
            long value = strtol(p, &end, 0);
            if (end != p && errno == 0 && value >= INT32_MIN && value <= INT32_MAX) {
                fclose(file);
                return (UINT)value;
            }
        }
    }
    fclose(file);
    return (UINT)default_value;
}

BOOL QueryPerformanceCounter(LARGE_INTEGER *counter)
{
    struct timespec now;
    if (!counter || clock_gettime(CLOCK_MONOTONIC, &now) != 0) return FALSE;
    counter->QuadPart = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
    return TRUE;
}

BOOL QueryPerformanceFrequency(LARGE_INTEGER *frequency)
{
    if (!frequency) return FALSE;
    frequency->QuadPart = 1000000000LL;
    return TRUE;
}

HANDLE CreateEventA(void *attributes, BOOL manual_reset, BOOL initial_state, const char *name)
{
    (void)attributes; (void)manual_reset; (void)initial_state; (void)name;
    return NULL;
}
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL wait_all, DWORD milliseconds)
{
    (void)count; (void)handles; (void)wait_all; (void)milliseconds;
    return WAIT_OBJECT_0;
}
HANDLE CreateEventW(void *attributes, BOOL manual_reset, BOOL initial_state, const WCHAR *name)
{
    (void)attributes; (void)manual_reset; (void)initial_state; (void)name;
    return NULL;
}
HANDLE CreateThread(void *attributes, SIZE_T stack_size, LPTHREAD_START_ROUTINE entry,
                    LPVOID parameter, DWORD flags, DWORD *thread_id)
{
    (void)attributes; (void)stack_size; (void)entry; (void)parameter; (void)flags; (void)thread_id;
    return NULL;
}
DWORD WaitForSingleObject(HANDLE handle, DWORD milliseconds)
{
    (void)handle; (void)milliseconds; return WAIT_OBJECT_0;
}
BOOL SetEvent(HANDLE handle) { (void)handle; return TRUE; }
BOOL ResetEvent(HANDLE handle) { (void)handle; return TRUE; }
BOOL CloseHandle(HANDLE handle) { (void)handle; return TRUE; }
BOOL SetThreadPriority(HANDLE thread, INT priority) { (void)thread; (void)priority; return TRUE; }
BOOL VirtualLock(LPVOID address, SIZE_T size) { (void)address; (void)size; return FALSE; }
BOOL VirtualUnlock(LPVOID address, SIZE_T size) { (void)address; (void)size; return TRUE; }
HANDLE GetModuleHandleW(const WCHAR *module_name) { (void)module_name; return NULL; }
void *GetProcAddress(HANDLE module, const char *name) { (void)module; (void)name; return NULL; }
DWORD SetThreadExecutionState(DWORD flags) { (void)flags; return ES_CONTINUOUS; }
VOID OutputDebugStringW(const WCHAR *message) { (void)message; }
VOID Sleep(DWORD milliseconds) { (void)milliseconds; }
UINT timeBeginPeriod(UINT period) { (void)period; return 0u; }
UINT timeEndPeriod(UINT period) { (void)period; return 0u; }

/* In replay, the same fixed destination port is classified by the production
 * Gaming-Port policy. The configurable shared-MT list is intentionally empty. */
extern BOOL WinDivertNpConfigIsGamePort(UINT16 port);
BOOL WdnpFlowIsGamePort(const WDNP_CONFIG *cfg, UINT16 port)
{
    (void)cfg;
    return (port >= 27014u && port <= 27050u) ||
           (port >= 7000u && port <= 8000u) ||
           (port >= 54000u && port <= 54012u) ||
           (port >= 27016u && port <= 27024u) ||
           (port >= 5055u && port <= 5057u) ||
           port == 3074u || port == 3478u || port == 3479u || port == 3480u ||
           port == 25565u || port == 3659u || port == 9339u ||
           port == 10012u || port == 8088u;
}

/* Pattern Memory is intentionally off in this measurement fixture. */
WDNP_GB_MEMORY *WdnpGbMemoryStart(const char *path, uint32_t in_mode,
    uint32_t out_mode, uint32_t gap_split, uint32_t min_bursts,
    uint32_t min_sessions, uint32_t max_cv, uint32_t decay_permille)
{
    (void)path; (void)in_mode; (void)out_mode; (void)gap_split;
    (void)min_bursts; (void)min_sessions; (void)max_cv; (void)decay_permille;
    return NULL;
}
void WdnpGbMemoryStop(WDNP_GB_MEMORY *memory) { (void)memory; }
int WdnpGbMemoryTrainFromTraceDirectoryEx(WDNP_GB_MEMORY *memory,
    const wchar_t *directory, uint32_t timeout, void *stop_event)
{
    (void)memory; (void)directory; (void)timeout; (void)stop_event;
    return 0;
}
int WdnpGbMemoryTrainFromTraceDirectoryEx2(WDNP_GB_MEMORY *memory,
    const wchar_t *directory, uint32_t timeout, void *stop_event,
    const wchar_t *active_trace_path)
{
    (void)memory; (void)directory; (void)timeout; (void)stop_event;
    (void)active_trace_path;
    return 0;
}
void WdnpGbMemoryGetDiagnostic(char *path, uint32_t path_chars,
    char *result, uint32_t result_chars, char *stage, uint32_t stage_chars,
    uint32_t *error, uint32_t *nodes, uint32_t *eligible)
{
    if (path && path_chars) path[0] = '\0';
    if (result && result_chars) result[0] = '\0';
    if (stage && stage_chars) stage[0] = '\0';
    if (error) *error = 0u;
    if (nodes) *nodes = 0u;
    if (eligible) *eligible = 0u;
}
void WdnpGbMemoryObserve(WDNP_GB_MEMORY *memory, WDNP_GB_MEMORY_FLOW *flow,
    uint8_t direction, uint8_t protocol, uint32_t packet_size,
    uint64_t timestamp_us, uint32_t logic)
{
    (void)memory; (void)flow; (void)direction; (void)protocol;
    (void)packet_size; (void)timestamp_us; (void)logic;
}
uint64_t WdnpGbMemoryApplyDeadline(WDNP_GB_MEMORY *memory,
    WDNP_GB_MEMORY_FLOW *flow, uint8_t direction, uint32_t logic,
    uint32_t mode, int predictive_enabled, int direction_enabled,
    int prediction_allowed, int cold_arm, uint32_t cold_packets,
    uint64_t now_us, uint64_t incumbent_deadline_us)
{
    (void)memory; (void)flow; (void)direction; (void)logic; (void)mode;
    (void)predictive_enabled; (void)direction_enabled; (void)prediction_allowed;
    (void)cold_arm; (void)cold_packets; (void)now_us;
    return incumbent_deadline_us;
}

int WdnpGbMemoryIsDriftShadow(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow, int enabled)
{
    (void)memory; (void)flow; (void)enabled;
    return 0;
}

void WdnpGbMemoryObserveEx(WDNP_GB_MEMORY *memory, WDNP_GB_MEMORY_FLOW *flow,
    uint8_t direction, uint8_t protocol, uint32_t packet_size,
    uint64_t timestamp_us, uint32_t logic, uint64_t base_interval_us,
    int drift_guard_enabled, int drift_score_valid)
{
    (void)memory; (void)flow; (void)direction; (void)protocol;
    (void)packet_size; (void)timestamp_us; (void)logic;
    (void)base_interval_us; (void)drift_guard_enabled; (void)drift_score_valid;
}

uint64_t WdnpGbMemoryApplyDeadlineEx(WDNP_GB_MEMORY *memory,
    WDNP_GB_MEMORY_FLOW *flow, uint8_t direction, uint32_t logic,
    uint32_t mode, int predictive_enabled, int direction_enabled,
    int prediction_allowed, int cold_arm, uint32_t cold_packets,
    uint32_t blend_mode, int drift_guard_enabled,
    uint64_t now_us, uint64_t incumbent_deadline_us)
{
    (void)memory; (void)flow; (void)direction; (void)logic; (void)mode;
    (void)predictive_enabled; (void)direction_enabled; (void)prediction_allowed;
    (void)cold_arm; (void)cold_packets; (void)blend_mode;
    (void)drift_guard_enabled; (void)now_us;
    return incumbent_deadline_us;
}
uint32_t WdnpGbMemoryGeneration(const WDNP_GB_MEMORY *memory) { (void)memory; return 0u; }
char *WdnpGbMemoryStatsJson(const WDNP_GB_MEMORY *memory) { (void)memory; return NULL; }

/* TrafficTrace must stay disabled in replay; stubs catch any accidental use. */
WDNP_GB_TRACE *WdnpGbTraceStart(const WDNP_CFG_GAME_BUBBLE *cfg) { (void)cfg; return NULL; }
void WdnpGbTraceStop(WDNP_GB_TRACE *trace) { (void)trace; }
void WdnpGbTraceRecord(WDNP_GB_TRACE *trace, const WDNP_FLOW_KEY *key,
    UINT8 direction, UINT32 packet_size, UINT64 timestamp_us)
{ (void)trace; (void)key; (void)direction; (void)packet_size; (void)timestamp_us; }
void WdnpGbTraceRecordBaseline(WDNP_GB_TRACE *trace, const WDNP_FLOW_KEY *key,
    UINT8 direction, UINT32 logic, UINT64 timestamp_us, UINT64 deadline_us)
{ (void)trace; (void)key; (void)direction; (void)logic; (void)timestamp_us; (void)deadline_us; }
void WdnpGbTraceGetBaselineStats(const WDNP_GB_TRACE *trace, UINT64 *written,
    UINT64 *dropped, UINT64 *bytes)
{ (void)trace; if (written) *written=0; if (dropped) *dropped=0; if (bytes) *bytes=0; }
void WdnpGbTraceGetStats(const WDNP_GB_TRACE *trace, BOOL *enabled,
    UINT64 *written, UINT64 *dropped, UINT64 *bytes)
{ (void)trace; if (enabled) *enabled=FALSE; if (written) *written=0; if (dropped) *dropped=0; if (bytes) *bytes=0; }
BOOL WdnpGbTraceGetPath(const WDNP_GB_TRACE *trace, WCHAR *path, UINT chars)
{ (void)trace; if (path && chars) path[0]=L'\0'; return FALSE; }
BOOL WdnpGbTraceGetDirectory(const WDNP_GB_TRACE *trace, WCHAR *path, UINT chars)
{ (void)trace; if (path && chars) path[0]=L'\0'; return FALSE; }
DWORD WdnpGbTraceGetLastWriteError(const WDNP_GB_TRACE *trace) { (void)trace; return 0u; }
