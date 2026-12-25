#ifndef TESTS_PORTABLE_WIN32_STUBS_WINDOWS_H
#define TESTS_PORTABLE_WIN32_STUBS_WINDOWS_H

#include <stdint.h>
#include <stddef.h>
#include <wchar.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

typedef uint8_t BYTE, UINT8, UCHAR, INT8;
typedef char CHAR;
typedef uint16_t UINT16, USHORT, WORD;
typedef uint32_t UINT, UINT32, ULONG, DWORD;
typedef uint64_t UINT64, ULONGLONG;
typedef int64_t INT64;
typedef int32_t BOOL, LONG, INT, HRESULT;
typedef int64_t LONG64;
typedef size_t SIZE_T;
typedef void VOID;
typedef void *PVOID;
typedef void *LPVOID;
typedef void *HANDLE;
typedef HANDLE HMODULE;
typedef uintptr_t ULONG_PTR;
typedef intptr_t LONG_PTR;
typedef wchar_t WCHAR;
typedef ULONG *PULONG;
typedef unsigned char BOOLEAN;
typedef LONG NTSTATUS;

typedef struct _CRITICAL_SECTION { int unused; } CRITICAL_SECTION;
typedef union _LARGE_INTEGER { struct { uint32_t LowPart; int32_t HighPart; }; int64_t QuadPart; } LARGE_INTEGER;
typedef DWORD ( *LPTHREAD_START_ROUTINE)(LPVOID);

#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#define WINAPI
#define CALLBACK
#define NTAPI
#define __inline inline
#define _TRUNCATE ((size_t)-1)
#define ERROR_SUCCESS 0u
#define ERROR_NOT_ENOUGH_MEMORY 8u
#define ERROR_GEN_FAILURE 31u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_WRITE_FAULT 29u
#define HEAP_ZERO_MEMORY 0x00000008u
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
#define ES_CONTINUOUS 0x80000000u
#define ES_SYSTEM_REQUIRED 0x00000001u
#define ES_DISPLAY_REQUIRED 0x00000002u
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define MemoryBarrier() __sync_synchronize()
#define ZeroMemory(destination, length) memset((destination), 0, (length))

static inline LONG InterlockedCompareExchange(volatile LONG *target, LONG exchange, LONG compare)
{
    return __sync_val_compare_and_swap(target, compare, exchange);
}
static inline LONG InterlockedExchange(volatile LONG *target, LONG value)
{
    return __sync_lock_test_and_set(target, value);
}
static inline LONG InterlockedIncrement(volatile LONG *target) { return __sync_add_and_fetch(target, 1); }
static inline LONG InterlockedDecrement(volatile LONG *target) { return __sync_sub_and_fetch(target, 1); }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *target, LONG64 exchange, LONG64 compare)
{
    return __sync_val_compare_and_swap(target, compare, exchange);
}
static inline LONG64 InterlockedExchange64(volatile LONG64 *target, LONG64 value)
{
    return __sync_lock_test_and_set(target, value);
}
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *target, LONG64 value)
{
    return __sync_fetch_and_add(target, value);
}
static inline LONG64 InterlockedIncrement64(volatile LONG64 *target) { return __sync_add_and_fetch(target, 1); }
static inline LONG64 InterlockedAdd64(volatile LONG64 *target, LONG64 value) { return __sync_add_and_fetch(target, value); }
static inline LONG64 InterlockedDecrement64(volatile LONG64 *target) { return __sync_sub_and_fetch(target, 1); }

static inline HANDLE GetProcessHeap(void) { return (HANDLE)(uintptr_t)1u; }
static inline LPVOID HeapAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    (void)heap;
    return (flags & HEAP_ZERO_MEMORY) ? calloc(1u, bytes) : malloc(bytes);
}
static inline BOOL HeapFree(HANDLE heap, DWORD flags, LPVOID block)
{
    (void)heap; (void)flags; free(block); return TRUE;
}
static inline VOID InitializeCriticalSection(CRITICAL_SECTION *cs) { (void)cs; }
static inline VOID DeleteCriticalSection(CRITICAL_SECTION *cs) { (void)cs; }
static inline VOID EnterCriticalSection(CRITICAL_SECTION *cs) { (void)cs; }
static inline VOID LeaveCriticalSection(CRITICAL_SECTION *cs) { (void)cs; }

DWORD GetLastError(VOID);
VOID SetLastError(DWORD error);
DWORD GetTempPathA(DWORD length, char *buffer);
UINT GetTempFileNameA(const char *path, const char *prefix, UINT unique, char *buffer);
BOOL CreateDirectoryA(const char *path, void *security);
BOOL DeleteFileA(const char *path);
BOOL RemoveDirectoryA(const char *path);
int _snprintf_s(char *buffer, size_t size, size_t count, const char *format, ...);
int strcpy_s(char *destination, size_t size, const char *source);
UINT GetPrivateProfileIntA(const char *section, const char *key, INT default_value, const char *path);
BOOL QueryPerformanceCounter(LARGE_INTEGER *counter);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *frequency);

HANDLE CreateEventW(void *attributes, BOOL manual_reset, BOOL initial_state, const WCHAR *name);
HANDLE CreateThread(void *attributes, SIZE_T stack_size, LPTHREAD_START_ROUTINE entry,
                    LPVOID parameter, DWORD flags, DWORD *thread_id);
DWORD WaitForSingleObject(HANDLE handle, DWORD milliseconds);
HANDLE CreateEventA(void *attributes, BOOL manual_reset, BOOL initial_state, const char *name);
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL wait_all, DWORD milliseconds);
BOOL SetEvent(HANDLE handle);
BOOL ResetEvent(HANDLE handle);
BOOL CloseHandle(HANDLE handle);
BOOL SetThreadPriority(HANDLE thread, INT priority);
BOOL VirtualLock(LPVOID address, SIZE_T size);
BOOL VirtualUnlock(LPVOID address, SIZE_T size);
HANDLE GetModuleHandleW(const WCHAR *module_name);
void *GetProcAddress(HANDLE module, const char *name);
DWORD SetThreadExecutionState(DWORD flags);
VOID OutputDebugStringW(const WCHAR *message);
VOID Sleep(DWORD milliseconds);

#endif
