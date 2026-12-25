#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <limits.h>
#include "windivert_np_gamebubble_memory_trainer.h"
#include "windivert_np_gamebubble_trace_format.h"

/*
 * Native trainer foundation.
 *
 * The on-disk GBTR contract is intentionally shared with the capture writer.
 * This module validates a complete session before making any record eligible
 * for training. In particular, a truncated file, a missing footer, a bad
 * record size, a non-zero reserved field, or a dropped-record ratio above 1%
 * is rejected as a whole. No input file is changed here.
 */

#define GBMT_MAX_TRACE_BYTES (1024ULL * 1024ULL * 1024ULL)
#define GBMT_MAX_RECORDS (GBMT_MAX_TRACE_BYTES / sizeof(WDNP_GBTR_RECORD))
#define GBMT_TRAINING_BLOCK_US 10000000ULL

static void gbmt_set_result(WDNP_GBM_TRAINER_RESULT *r,
                            const char *stage, const char *reason, DWORD error)
{
    if (!r) return;
    strncpy_s(r->Stage, sizeof(r->Stage), stage ? stage : "unknown", _TRUNCATE);
    strncpy_s(r->Reason, sizeof(r->Reason), reason ? reason : "unknown", _TRUNCATE);
    r->Win32Error = error;
}

static BOOL gbmt_read_exact(FILE *fp, void *buffer, size_t bytes)
{
    return bytes == 0u || fread(buffer, 1u, bytes, fp) == bytes;
}

BOOL WdnpGbMemoryTrainerValidateTrace(
    const WCHAR *path, uint32_t gap_split_us,
    uint64_t *records_read, uint64_t *records_dropped, DWORD *error)
{
    FILE *fp = NULL;
    WDNP_GBTR_HEADER header;
    WDNP_GBTR_FOOTER footer;
    LARGE_INTEGER file_size;
    HANDLE file = INVALID_HANDLE_VALUE;
    uint64_t payload_bytes, complete_bytes, expected_records, i;
    WDNP_GBTR_RECORD record;
    BOOL has_footer = FALSE, ok = FALSE;
    if (records_read) *records_read = 0u;
    if (records_dropped) *records_dropped = 0u;
    if (error) *error = ERROR_SUCCESS;
    if (!path || !path[0] || gap_split_us < 1000u || gap_split_us > 20000000u) {
        if (error) *error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = GetLastError();
        return FALSE;
    }
    if (!GetFileSizeEx(file, &file_size) ||
        file_size.QuadPart < (LONGLONG)sizeof(header) ||
        (uint64_t)file_size.QuadPart > GBMT_MAX_TRACE_BYTES) {
        if (error) *error = ERROR_FILE_INVALID;
        goto done;
    }
    CloseHandle(file);
    file = INVALID_HANDLE_VALUE;
    if (_wfopen_s(&fp, path, L"rb") != 0 || !fp) {
        if (error) *error = ERROR_OPEN_FAILED;
        goto done;
    }
    if (!gbmt_read_exact(fp, &header, sizeof(header)) ||
        header.Magic != WDNP_GBTR_MAGIC ||
        header.Version != WDNP_GBTR_VERSION ||
        header.HeaderBytes != sizeof(WDNP_GBTR_HEADER) ||
        header.RecordBytes != sizeof(WDNP_GBTR_RECORD) ||
        header.Flags != 0u || header.ReservedSalt != 0u || header.Reserved != 0u) {
        if (error) *error = ERROR_INVALID_DATA;
        goto done;
    }
    payload_bytes = (uint64_t)file_size.QuadPart - sizeof(header);
    if (payload_bytes >= sizeof(footer)) {
        if (_fseeki64(fp, (long long)((uint64_t)file_size.QuadPart - sizeof(footer)), SEEK_SET) != 0 ||
            !gbmt_read_exact(fp, &footer, sizeof(footer))) {
            if (error) *error = ERROR_READ_FAULT;
            goto done;
        }
        has_footer = footer.Magic == WDNP_GBTR_FOOTER_MAGIC;
    }
    if (has_footer) {
        if (footer.Bytes != sizeof(footer)) {
            if (error) *error = ERROR_INVALID_DATA;
            goto done;
        }
        payload_bytes -= sizeof(footer);
        /* A footer makes a partial record a malformed completed capture.
         * Recovery is only permitted when the footer is absent. */
        if (payload_bytes % sizeof(record) != 0u) {
            if (error) *error = ERROR_INVALID_DATA;
            goto done;
        }
    }
    complete_bytes = payload_bytes - (payload_bytes % sizeof(record));
    expected_records = complete_bytes / sizeof(record);
    if (expected_records > GBMT_MAX_RECORDS ||
        (has_footer && footer.RecordsWritten != expected_records)) {
        if (error) *error = ERROR_INVALID_DATA;
        goto done;
    }
    if (_fseeki64(fp, (long long)sizeof(header), SEEK_SET) != 0) {
        if (error) *error = ERROR_READ_FAULT;
        goto done;
    }
    for (i = 0u; i < expected_records; ++i) {
        if (!gbmt_read_exact(fp, &record, sizeof(record)) ||
            record.TimestampUs == 0u || record.PacketSize == 0u ||
            record.Direction > 1u || record.Reserved != 0u) {
            if (error) *error = ERROR_INVALID_DATA;
            goto done;
        }
    }
    if (has_footer) {
        uint64_t total;
        if (footer.RecordsDropped > UINT64_MAX - footer.RecordsWritten) {
            if (error) *error = ERROR_INVALID_DATA;
            goto done;
        }
        total = footer.RecordsWritten + footer.RecordsDropped;
        if (total && footer.RecordsDropped * 100u > total) {
            if (error) *error = ERROR_DATA_CHECKSUM_ERROR;
            goto done;
        }
        if (records_dropped) *records_dropped = footer.RecordsDropped;
    }
    /* Missing footer: retain every whole record and discard only the
     * incomplete tail, matching iter_trace() recovery semantics. */
    if (records_read) *records_read = expected_records;
    ok = TRUE;
done:
    if (fp) fclose(fp);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return ok;
}

/* Keep bucket math byte-for-byte aligned with gbmem_format.py. */
static const uint32_t gbmt_gap_edges[24] = {
    50u,75u,100u,150u,200u,300u,400u,600u,800u,1200u,1600u,2400u,
    3200u,4800u,6400u,9600u,12800u,19200u,25600u,38400u,51200u,
    76800u,102400u,153600u
};

static uint32_t gbmt_size_bucket(uint32_t value)
{
    uint32_t bucket = 0u;
    while (value > 1u && bucket < 15u) { value >>= 1; ++bucket; }
    return bucket;
}

static uint32_t gbmt_gap_bucket(uint64_t gap)
{
    uint32_t i;
    for (i = 0u; i < 24u; ++i) if (gap <= gbmt_gap_edges[i]) return i;
    return 23u;
}

static uint32_t gbmt_crc32(const BYTE *data, size_t bytes)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    for (i = 0u; i < bytes; ++i) {
        uint32_t bit;
        crc ^= data[i];
        for (bit = 0u; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

/*
 * Fail closed until the complete two-pass native trie builder and GBPM v6
 * publisher are available. This prevents a partially trained/sentinel model
 * from replacing a working database. The validator above is independently
 * usable by the directory worker and tests.
 */
BOOL WdnpGbMemoryTrainerBuildCandidate(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, WDNP_GBM_TRAINER_RESULT *result)
{
    (void)trace_directory;
    (void)candidate_path;
    (void)merge_database_path;
    (void)config;
    (void)stop_event;
    (void)gbmt_size_bucket;
    (void)gbmt_gap_bucket;
    (void)gbmt_crc32;
    if (result) {
        ZeroMemory(result, sizeof(*result));
        gbmt_set_result(result, "native-build", "native-prefix-trie-builder-not-yet-implemented",
                        ERROR_CALL_NOT_IMPLEMENTED);
    }
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}
