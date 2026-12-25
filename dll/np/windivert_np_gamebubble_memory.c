#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdint.h>
#include <limits.h>
#include "windivert_np_gamebubble_memory.h"
#include "config/windivert_control_center.h"

#define GBM_MAGIC 0x4D504247u /* GBPM */
#define GBM_VERSION 6u
#define GBM_HIST_MAGIC 0x484D4247u /* GBMH */
#define GBM_HASH_MAGIC 0x48544247u /* GBTH */
#define GBM_HASH_BYTES 32u
#define GBM_ROOT_COUNT (2u * 256u * WDNP_GBM_SIZE_BUCKETS)
#define GBM_CHILD_BUCKETS (WDNP_GBM_GAP_BUCKETS * WDNP_GBM_SIZE_BUCKETS)
#define GBM_FLAG_ELIGIBLE 0x00000001u
#define GBM_FLAG_ACTIVE_LOGIC_SHIFT 8u
#define GBM_FLAG_DIRECTION_IN 0x00010000u
#define GBM_DRIFT_STATE_SLOTS 2048u

typedef struct _GBM_DRIFT_STATE_SLOT {
    const WDNP_GB_MEMORY_FLOW *Owner;
    WDNP_GB_MEMORY_DRIFT_STATE State;
} GBM_DRIFT_STATE_SLOT;

#pragma pack(push, 1)
typedef struct _GBM_FILE_HEADER {
    UINT32 Magic;
    UINT16 Version;
    UINT16 HeaderBytes;
    UINT32 NodeBytes;
    UINT32 NodeCount;
    UINT32 GapSplitUs;
    UINT32 MinBursts;
    UINT32 MinSessions;
    UINT32 MaxCvPermille;
    UINT32 RootCount;
    UINT32 TrainingSessionCount;
    UINT32 RawRecordCount;
    UINT32 RawRecordBytes;
    UINT32 Crc32;
} GBM_FILE_HEADER;

typedef struct _GBM_RAW_RECORD {
    UINT64 TimestampUs;
    UINT32 FlowId;
    UINT32 PacketSize;
    UINT32 SessionId;
    UINT8 Direction;
    UINT8 Protocol;
    UINT16 Reserved;
} GBM_RAW_RECORD;

typedef struct _GBM_HIST_HEADER {
    UINT32 Magic;
    UINT32 Version;
    UINT32 RecordCount;
    UINT32 RecordBytes;
    UINT32 Crc32;
} GBM_HIST_HEADER;

typedef struct _GBM_HIST_RECORD {
    UINT32 NodeIndex;
    UINT32 GapUs;
    UINT32 Count;
} GBM_HIST_RECORD;

typedef struct _GBM_HASH_HEADER {
    UINT32 Magic;
    UINT32 Version;
    UINT32 RecordCount;
    UINT32 RecordBytes;
    UINT32 Crc32;
} GBM_HASH_HEADER;

typedef struct _GBM_NODE_V5 {
    UINT32 Child[GBM_CHILD_BUCKETS];
    UINT32 P10Us;
    UINT32 P50Us;
    UINT32 P90Us;
    UINT32 BurstCount;
    UINT32 SessionCount;
    UINT32 SampleCount;
    UINT32 Flags;
} GBM_NODE_V5;

typedef struct _GBM_NODE {
    UINT32 Child[GBM_CHILD_BUCKETS];
    UINT32 P10Us;
    UINT32 P50Us;
    UINT32 P90Us;
    UINT32 BurstCount;
    UINT32 SessionCount;
    UINT32 SampleCount;
    UINT32 Flags;
    UINT32 SuffixLink;
    UINT32 Mode2Us;
    UINT32 Mode2Permille;
} GBM_NODE;
#pragma pack(pop)

struct _WDNP_GB_MEMORY {
    GBM_FILE_HEADER Header;
    UINT32 *Roots;
    GBM_NODE *Nodes; /* 1-based; Nodes[0] is permanently empty. */
    GBM_RAW_RECORD *RawRecords;
    UINT32 RawRecordCount;
    BOOL HasMergeStats;
    WCHAR Path[MAX_PATH];
    UINT64 DatabaseBytes;
    SRWLOCK DatabaseLock;
    SRWLOCK DriftLock;
    HANDLE ReloadThread;
    volatile LONG ReloadStop;
    FILETIME LastWriteTime;
    UINT32 Generation;
    UINT32 ConfigGapSplitUs;
    UINT32 ConfigMinBursts;
    UINT32 ConfigMinSessions;
    UINT32 ConfigMaxCvPermille;
    UINT32 ConfigDecayPermille;
    volatile LONG64 Lookups[4][2];
    volatile LONG64 Matches[4][2];
    volatile LONG64 Overrides[4][2];
    volatile LONG64 Hits[4][2];
    volatile LONG64 Misses[4][2];
    volatile LONG64 Fallbacks[4][2];
    volatile LONG64 DisabledBursts[4][2];
    volatile LONG64 DriftGuardActivations[4][2];
    volatile LONG64 DriftGuardShadowedPackets[4][2];
    /* Runtime-only state table keyed by the stable per-direction Flow slot.
     * Keeping it here preserves WDNP_GB_FLOW byte layout and T6 Golden. */
    GBM_DRIFT_STATE_SLOT DriftStates[GBM_DRIFT_STATE_SLOTS];
};

/* Keep the last startup snapshot after WdnpGbMemoryStop for shutdown status. */
static SRWLOCK g_gbm_diagnostic_lock = SRWLOCK_INIT;
static WCHAR g_gbm_diagnostic_path[MAX_PATH];
static char g_gbm_diagnostic_result[32] = "not-attempted";
static char g_gbm_diagnostic_stage[96] = "not-attempted";
static DWORD g_gbm_diagnostic_error = ERROR_SUCCESS;
static UINT32 g_gbm_diagnostic_nodes, g_gbm_diagnostic_eligible_nodes;

static VOID gbm_set_diagnostic(const WDNP_GB_MEMORY *m, const char *result,
                               const char *stage, DWORD error)
{
    UINT32 i, nodes = m ? m->Header.NodeCount : 0u, eligible = 0u;
    if (m && m->Nodes) {
        for (i = 1u; i <= nodes; ++i)
            if ((m->Nodes[i].Flags & GBM_FLAG_ELIGIBLE) != 0u) ++eligible;
    }
    AcquireSRWLockExclusive(&g_gbm_diagnostic_lock);
    if (m && m->Path[0]) wcscpy_s(g_gbm_diagnostic_path, MAX_PATH, m->Path);
    else g_gbm_diagnostic_path[0] = L'\0';
    strncpy_s(g_gbm_diagnostic_result, sizeof(g_gbm_diagnostic_result),
              result ? result : "not-attempted", _TRUNCATE);
    strncpy_s(g_gbm_diagnostic_stage, sizeof(g_gbm_diagnostic_stage),
              stage ? stage : "not-attempted", _TRUNCATE);
    g_gbm_diagnostic_error = error;
    g_gbm_diagnostic_nodes = nodes;
    g_gbm_diagnostic_eligible_nodes = eligible;
    ReleaseSRWLockExclusive(&g_gbm_diagnostic_lock);
}

VOID WdnpGbMemoryGetDiagnostic(char *path_utf8, UINT32 path_chars,
    char *result, UINT32 result_chars, char *stage, UINT32 stage_chars,
    UINT32 *error, UINT32 *node_count, UINT32 *eligible_nodes)
{
    AcquireSRWLockShared(&g_gbm_diagnostic_lock);
    if (path_utf8 && path_chars) {
        path_utf8[0] = '\0';
        if (g_gbm_diagnostic_path[0])
            (void)WideCharToMultiByte(CP_UTF8, 0, g_gbm_diagnostic_path, -1,
                path_utf8, (int)path_chars, NULL, NULL);
    }
    if (result && result_chars)
        strncpy_s(result, result_chars, g_gbm_diagnostic_result, _TRUNCATE);
    if (stage && stage_chars)
        strncpy_s(stage, stage_chars, g_gbm_diagnostic_stage, _TRUNCATE);
    if (error) *error = g_gbm_diagnostic_error;
    if (node_count) *node_count = g_gbm_diagnostic_nodes;
    if (eligible_nodes) *eligible_nodes = g_gbm_diagnostic_eligible_nodes;
    ReleaseSRWLockShared(&g_gbm_diagnostic_lock);
}

static const UINT32 g_gbm_gap_edges[WDNP_GBM_GAP_BUCKETS] = {
    50u, 75u, 100u, 150u, 200u, 300u, 400u, 600u,
    800u, 1200u, 1600u, 2400u, 3200u, 4800u, 6400u, 9600u,
    12800u, 19200u, 25600u, 38400u, 51200u, 76800u, 102400u, 153600u
};

static UINT32 gbm_crc32_update(UINT32 crc, const BYTE *data, SIZE_T bytes)
{
    SIZE_T i;
    for (i = 0; i < bytes; ++i) {
        UINT32 bit;
        crc ^= data[i];
        for (bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (UINT32)-(LONG)(crc & 1u));
    }
    return crc;
}

static UINT32 gbm_crc32_three_parts(const BYTE *a, SIZE_T a_bytes,
                                        const BYTE *b, SIZE_T b_bytes,
                                        const BYTE *c, SIZE_T c_bytes)
{
    UINT32 crc = 0xFFFFFFFFu;
    crc = gbm_crc32_update(crc, a, a_bytes);
    crc = gbm_crc32_update(crc, b, b_bytes);
    crc = gbm_crc32_update(crc, c, c_bytes);
    return ~crc;
}

static UINT32 gbm_size_bucket(UINT32 size)
{
    UINT32 bucket = 0;
    if (size == 0u) return 0u;
    while (size > 1u && bucket + 1u < WDNP_GBM_SIZE_BUCKETS) {
        size >>= 1;
        ++bucket;
    }
    return bucket;
}

static UINT32 gbm_gap_bucket(UINT64 gap)
{
    UINT32 i;
    for (i = 0; i < WDNP_GBM_GAP_BUCKETS; ++i)
        if (gap <= g_gbm_gap_edges[i]) return i;
    return WDNP_GBM_GAP_BUCKETS - 1u;
}

#ifdef WDNP_GB_TEST_HOOKS
UINT32 WdnpGbMemoryTestGapBucket(UINT64 gap)
{
    return gbm_gap_bucket(gap);
}

UINT32 WdnpGbMemoryTestSizeBucket(UINT32 size)
{
    return gbm_size_bucket(size);
}
#endif

static UINT32 gbm_find_child_with_neighbor_gap_bucket(
    const GBM_NODE *parent, UINT64 gap, UINT32 packet_size)
{
    UINT32 bucket, size_bucket, candidate;
    if (!parent || gap == 0u) return 0u;
    bucket = gbm_gap_bucket(gap);
    size_bucket = gbm_size_bucket(packet_size);
    candidate = bucket * WDNP_GBM_SIZE_BUCKETS + size_bucket;
    if (parent->Child[candidate] != 0u) return parent->Child[candidate];
    if (bucket > 0u) {
        candidate = (bucket - 1u) * WDNP_GBM_SIZE_BUCKETS + size_bucket;
        if (parent->Child[candidate] != 0u) return parent->Child[candidate];
    }
    if (bucket + 1u < WDNP_GBM_GAP_BUCKETS) {
        candidate = (bucket + 1u) * WDNP_GBM_SIZE_BUCKETS + size_bucket;
        if (parent->Child[candidate] != 0u) return parent->Child[candidate];
    }
    return 0u;
}

static BOOL gbm_resolve_path(const char *database_path,
                             WCHAR out[MAX_PATH])
{
    WCHAR local[MAX_PATH], expanded[MAX_PATH], absolute[MAX_PATH];
    DWORD n;
    if (database_path && database_path[0]) {
        char ansi[MAX_PATH];
        DWORD written = ExpandEnvironmentStringsA(
            database_path, ansi, MAX_PATH);
        if (written == 0u || written > MAX_PATH ||
            MultiByteToWideChar(CP_ACP, 0, ansi, -1, expanded, MAX_PATH) == 0)
            return FALSE;
    } else {
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        if (n == 0u || n >= MAX_PATH) return FALSE;
        if (_snwprintf_s(expanded, MAX_PATH, _TRUNCATE,
            L"%ls\\NP\\GameBubble\\traffic-memory.gbpm", local) < 0)
            return FALSE;
    }
    n = GetFullPathNameW(expanded, MAX_PATH, absolute, NULL);
    if (n == 0u || n >= MAX_PATH) return FALSE;
    wcscpy_s(out, MAX_PATH, absolute);
    return TRUE;
}

static BOOL gbm_load_database(WDNP_GB_MEMORY *m)
{
    FILE *fp = NULL;
    GBM_FILE_HEADER h;
    UINT32 *roots = NULL;
    GBM_NODE *nodes = NULL;
    GBM_RAW_RECORD *raw_records = NULL;
    GBM_HIST_RECORD *hist_records = NULL;
    UINT64 *hist_sums = NULL;
    BYTE *hash_records = NULL;
    SIZE_T root_bytes, node_bytes, file_node_bytes, raw_bytes;
    SIZE_T hist_bytes = 0u, hash_bytes = 0u;
    UINT32 file_node_size, i, hist_count = 0u;
    GBM_NODE_V5 *legacy_nodes = NULL;
    BOOL has_merge_stats = FALSE, has_trace_hashes = FALSE;
    if (!m || !m->Path[0]) return FALSE;
    if (_wfopen_s(&fp, m->Path, L"rb") != 0 || !fp) return FALSE;
    {
        WIN32_FILE_ATTRIBUTE_DATA attributes;
        if (GetFileAttributesExW(m->Path, GetFileExInfoStandard, &attributes))
            m->DatabaseBytes = ((UINT64)attributes.nFileSizeHigh << 32) |
                               (UINT64)attributes.nFileSizeLow;
    }
    if (fread(&h, 1, sizeof(h), fp) != sizeof(h)) goto fail;
    if (h.Magic != GBM_MAGIC ||
        (h.Version != 4u && h.Version != 5u && h.Version != GBM_VERSION) ||
        h.HeaderBytes != sizeof(h) ||
        h.NodeCount == 0u ||
        h.NodeCount > 2u * WDNP_GBM_MAX_NODES_PER_DIRECTION ||
        h.RootCount != GBM_ROOT_COUNT ||
        h.TrainingSessionCount == 0u ||
        h.RawRecordCount > (UINT32_MAX / sizeof(GBM_RAW_RECORD)) ||
        (UINT64)h.RawRecordBytes !=
            (UINT64)h.RawRecordCount * sizeof(GBM_RAW_RECORD) ||
        h.MaxCvPermille < 1u || h.MaxCvPermille > 1000u ||
        h.MinBursts < 1u || h.MinSessions < 1u ||
        h.GapSplitUs < 1000u || h.GapSplitUs > 20000000u)
        goto fail;
    file_node_size = h.Version == GBM_VERSION ?
        (UINT32)sizeof(GBM_NODE) : (UINT32)sizeof(GBM_NODE_V5);
    if (h.NodeBytes != file_node_size) goto fail;
    root_bytes = (SIZE_T)h.RootCount * sizeof(UINT32);
    node_bytes = ((SIZE_T)h.NodeCount + 1u) * sizeof(GBM_NODE);
    file_node_bytes = (SIZE_T)h.NodeCount * (SIZE_T)file_node_size;
    raw_bytes = (SIZE_T)h.RawRecordBytes;
    if (root_bytes > SIZE_MAX - file_node_bytes ||
        root_bytes + file_node_bytes > SIZE_MAX - raw_bytes ||
        node_bytes / sizeof(GBM_NODE) != (SIZE_T)h.NodeCount + 1u)
        goto fail;

    roots = (UINT32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, root_bytes);
    nodes = (GBM_NODE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, node_bytes);
    if (raw_bytes != 0u)
        raw_records = (GBM_RAW_RECORD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, raw_bytes);
    if (!roots || !nodes || (raw_bytes != 0u && !raw_records)) goto fail;
    if (fread(roots, 1, root_bytes, fp) != root_bytes) goto fail;
    if (h.Version == GBM_VERSION) {
        if (fread(&nodes[1], 1, file_node_bytes, fp) != file_node_bytes)
            goto fail;
    } else {
        legacy_nodes = (GBM_NODE_V5 *)HeapAlloc(
            GetProcessHeap(), HEAP_ZERO_MEMORY,
            ((SIZE_T)h.NodeCount + 1u) * sizeof(GBM_NODE_V5));
        if (!legacy_nodes ||
            fread(&legacy_nodes[1], 1, file_node_bytes, fp) != file_node_bytes)
            goto fail;
        for (i = 1u; i <= h.NodeCount; ++i) {
            CopyMemory(nodes[i].Child, legacy_nodes[i].Child,
                       sizeof(nodes[i].Child));
            nodes[i].P10Us = legacy_nodes[i].P10Us;
            nodes[i].P50Us = legacy_nodes[i].P50Us;
            nodes[i].P90Us = legacy_nodes[i].P90Us;
            nodes[i].BurstCount = legacy_nodes[i].BurstCount;
            nodes[i].SessionCount = legacy_nodes[i].SessionCount;
            nodes[i].SampleCount = legacy_nodes[i].SampleCount;
            nodes[i].Flags = legacy_nodes[i].Flags;
            nodes[i].SuffixLink = 0u;
            nodes[i].Mode2Us = 0u;
            nodes[i].Mode2Permille = 0u;
        }
    }
    if (raw_bytes != 0u && fread(raw_records, 1, raw_bytes, fp) != raw_bytes)
        goto fail;
    {
        int first = fgetc(fp);
        if (first != EOF) {
            GBM_HIST_HEADER hist_header;
            UINT32 previous_node = 0u, previous_gap = 0u;
            BYTE *header_bytes = (BYTE *)&hist_header;
            header_bytes[0] = (BYTE)first;
            if (fread(header_bytes + 1, 1, sizeof(hist_header) - 1u, fp) !=
                sizeof(hist_header) - 1u)
                goto fail;
            if (hist_header.Magic != GBM_HIST_MAGIC ||
                hist_header.Version != 1u ||
                hist_header.RecordCount > UINT32_MAX / sizeof(GBM_HIST_RECORD) ||
                hist_header.RecordBytes !=
                    hist_header.RecordCount * sizeof(GBM_HIST_RECORD))
                goto fail;
            hist_count = hist_header.RecordCount;
            hist_bytes = (SIZE_T)hist_header.RecordBytes;
            if (hist_bytes != 0u) {
                hist_records = (GBM_HIST_RECORD *)HeapAlloc(
                    GetProcessHeap(), 0, hist_bytes);
                if (!hist_records ||
                    fread(hist_records, 1, hist_bytes, fp) != hist_bytes)
                    goto fail;
            }
            hist_sums = (UINT64 *)HeapAlloc(GetProcessHeap(),
                HEAP_ZERO_MEMORY, ((SIZE_T)h.NodeCount + 1u) * sizeof(UINT64));
            if (!hist_sums) goto fail;
            if ((~gbm_crc32_update(0xFFFFFFFFu,
                    (const BYTE *)hist_records, hist_bytes)) != hist_header.Crc32)
                goto fail;
            for (i = 0u; i < hist_count; ++i) {
                GBM_HIST_RECORD *record = &hist_records[i];
                if (record->NodeIndex == 0u ||
                    record->NodeIndex > h.NodeCount ||
                    record->GapUs == 0u || record->GapUs > h.GapSplitUs ||
                    record->Count == 0u ||
                    record->NodeIndex < previous_node ||
                    (record->NodeIndex == previous_node &&
                     record->GapUs <= previous_gap) ||
                    UINT64_MAX - hist_sums[record->NodeIndex] < record->Count)
                    goto fail;
                previous_node = record->NodeIndex;
                previous_gap = record->GapUs;
                hist_sums[record->NodeIndex] += record->Count;
            }
            for (i = 1u; i <= h.NodeCount; ++i)
                if (hist_sums[i] != nodes[i].SampleCount) goto fail;
            has_merge_stats = TRUE;
        }
    }
    {
        int first = fgetc(fp);
        if (first != EOF) {
            GBM_HASH_HEADER hash_header;
            BYTE *header_bytes = (BYTE *)&hash_header;
            header_bytes[0] = (BYTE)first;
            if (fread(header_bytes + 1, 1, sizeof(hash_header) - 1u, fp) !=
                sizeof(hash_header) - 1u)
                goto fail;
            if (hash_header.Magic != GBM_HASH_MAGIC ||
                hash_header.Version != 1u ||
                hash_header.RecordCount == 0u ||
                hash_header.RecordCount > UINT32_MAX / GBM_HASH_BYTES ||
                hash_header.RecordBytes !=
                    hash_header.RecordCount * GBM_HASH_BYTES)
                goto fail;
            hash_bytes = (SIZE_T)hash_header.RecordBytes;
            if (hash_bytes != 0u) {
                hash_records = (BYTE *)HeapAlloc(GetProcessHeap(), 0, hash_bytes);
                if (!hash_records ||
                    fread(hash_records, 1, hash_bytes, fp) != hash_bytes)
                    goto fail;
            }
            if ((~gbm_crc32_update(0xFFFFFFFFu, hash_records, hash_bytes)) !=
                hash_header.Crc32)
                goto fail;
            has_trace_hashes = TRUE;
        }
    }
    if (fgetc(fp) != EOF) goto fail;
    for (i = 0; i < h.RawRecordCount; ++i) {
        if (raw_records[i].TimestampUs == 0u ||
            raw_records[i].PacketSize == 0u ||
            raw_records[i].SessionId >= h.TrainingSessionCount ||
            raw_records[i].Direction > 1u ||
            raw_records[i].Reserved != 0u)
            goto fail;
    }
    if (gbm_crc32_three_parts((const BYTE *)roots, root_bytes,
            h.Version == GBM_VERSION ? (const BYTE *)&nodes[1] :
                                       (const BYTE *)&legacy_nodes[1],
            file_node_bytes, (const BYTE *)raw_records, raw_bytes) != h.Crc32)
        goto fail;
    if (legacy_nodes) {
        HeapFree(GetProcessHeap(), 0, legacy_nodes);
        legacy_nodes = NULL;
    }
    for (i = 0; i < GBM_ROOT_COUNT; ++i) {
        UINT32 root = roots[i];
        UINT32 expected_direction = i / (256u * WDNP_GBM_SIZE_BUCKETS);
        if (root > h.NodeCount) goto fail;
        if (root != 0u &&
            (((nodes[root].Flags & GBM_FLAG_DIRECTION_IN) != 0u) !=
             (expected_direction != 0u)))
            goto fail;
    }
    for (i = 1; i <= h.NodeCount; ++i) {
        UINT32 j;
        UINT32 allowed_flags = GBM_FLAG_ELIGIBLE |
            GBM_FLAG_DIRECTION_IN | (0xFu << GBM_FLAG_ACTIVE_LOGIC_SHIFT);
        if (nodes[i].P10Us > nodes[i].P50Us ||
            nodes[i].P50Us > nodes[i].P90Us ||
            nodes[i].P90Us > h.GapSplitUs ||
            nodes[i].SessionCount > nodes[i].BurstCount ||
            nodes[i].BurstCount > nodes[i].SampleCount ||
            nodes[i].SuffixLink > h.NodeCount ||
            (nodes[i].SuffixLink != 0u && nodes[i].SuffixLink >= i) ||
            nodes[i].Mode2Us > h.GapSplitUs ||
            nodes[i].Mode2Permille > 1000u ||
            ((nodes[i].Mode2Us == 0u) != (nodes[i].Mode2Permille == 0u)) ||
            (nodes[i].Flags & ~allowed_flags) != 0u ||
            ((nodes[i].Flags & (0xFu << GBM_FLAG_ACTIVE_LOGIC_SHIFT)) != 0u &&
             (nodes[i].Flags & GBM_FLAG_ELIGIBLE) == 0u))
            goto fail;
        if (nodes[i].SuffixLink != 0u &&
            (((nodes[nodes[i].SuffixLink].Flags & GBM_FLAG_DIRECTION_IN) != 0u) !=
             ((nodes[i].Flags & GBM_FLAG_DIRECTION_IN) != 0u)))
            goto fail;
        for (j = 0; j < GBM_CHILD_BUCKETS; ++j) {
            UINT32 child = nodes[i].Child[j];
            if (child > h.NodeCount) goto fail;
            if (child != 0u && child <= i) goto fail;
            if (child != 0u &&
                (((nodes[child].Flags & GBM_FLAG_DIRECTION_IN) != 0u) !=
                 ((nodes[i].Flags & GBM_FLAG_DIRECTION_IN) != 0u)))
                goto fail;
        }
    }
    m->Header = h;
    m->Roots = roots;
    m->Nodes = nodes;
    m->RawRecords = raw_records;
    m->RawRecordCount = h.RawRecordCount;
    m->HasMergeStats = has_merge_stats && has_trace_hashes;
    if (hist_records) HeapFree(GetProcessHeap(), 0, hist_records);
    if (hist_sums) HeapFree(GetProcessHeap(), 0, hist_sums);
    if (hash_records) HeapFree(GetProcessHeap(), 0, hash_records);
    fclose(fp);
    return TRUE;
fail:
    if (fp) fclose(fp);
    if (legacy_nodes) HeapFree(GetProcessHeap(), 0, legacy_nodes);
    if (raw_records) HeapFree(GetProcessHeap(), 0, raw_records);
    if (hist_records) HeapFree(GetProcessHeap(), 0, hist_records);
    if (hist_sums) HeapFree(GetProcessHeap(), 0, hist_sums);
    if (hash_records) HeapFree(GetProcessHeap(), 0, hash_records);
    if (roots) HeapFree(GetProcessHeap(), 0, roots);
    if (nodes) HeapFree(GetProcessHeap(), 0, nodes);
    return FALSE;
}

static VOID gbm_free_database_parts(UINT32 *roots, GBM_NODE *nodes,
                                      GBM_RAW_RECORD *raw_records)
{
    if (raw_records) HeapFree(GetProcessHeap(), 0, raw_records);
    if (roots) HeapFree(GetProcessHeap(), 0, roots);
    if (nodes) HeapFree(GetProcessHeap(), 0, nodes);
}

static BOOL gbm_get_write_time(const WCHAR *path, FILETIME *write_time)
{
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!path || !write_time ||
        !GetFileAttributesExW(path, GetFileExInfoStandard, &attributes))
        return FALSE;
    *write_time = attributes.ftLastWriteTime;
    return TRUE;
}

static DWORD WINAPI gbm_reload_thread(LPVOID context)
{
    WDNP_GB_MEMORY *m = (WDNP_GB_MEMORY *)context;
    while (InterlockedCompareExchange(&m->ReloadStop, 0, 0) == 0) {
        FILETIME observed;
        if (gbm_get_write_time(m->Path, &observed) &&
            CompareFileTime(&observed, &m->LastWriteTime) != 0) {
            WDNP_GB_MEMORY candidate;
            ZeroMemory(&candidate, sizeof(candidate));
            wcscpy_s(candidate.Path, MAX_PATH, m->Path);
            if (gbm_load_database(&candidate) &&
                candidate.Header.GapSplitUs == m->ConfigGapSplitUs &&
                candidate.Header.MinBursts == m->ConfigMinBursts &&
                candidate.Header.MinSessions == m->ConfigMinSessions &&
                candidate.Header.MaxCvPermille == m->ConfigMaxCvPermille) {
                UINT32 *old_roots;
                GBM_NODE *old_nodes;
                GBM_RAW_RECORD *old_raw;
                AcquireSRWLockExclusive(&m->DatabaseLock);
                old_roots = m->Roots;
                old_nodes = m->Nodes;
                old_raw = m->RawRecords;
                m->Roots = candidate.Roots;
                m->Nodes = candidate.Nodes;
                m->RawRecords = candidate.RawRecords;
                m->RawRecordCount = candidate.RawRecordCount;
                m->HasMergeStats = candidate.HasMergeStats;
                m->Header = candidate.Header;
                m->DatabaseBytes = candidate.DatabaseBytes;
                candidate.Roots = NULL;
                candidate.Nodes = NULL;
                candidate.RawRecords = NULL;
                if (++m->Generation == 0u) m->Generation = 1u;
                m->LastWriteTime = observed;
                ReleaseSRWLockExclusive(&m->DatabaseLock);
                gbm_free_database_parts(old_roots, old_nodes, old_raw);
                OutputDebugStringW(L"[GameBubble Memory] hot-reloaded validated database: ");
                OutputDebugStringW(m->Path);
                OutputDebugStringW(L"\n");
            } else {
                gbm_free_database_parts(candidate.Roots, candidate.Nodes,
                                        candidate.RawRecords);
                m->LastWriteTime = observed;
                OutputDebugStringW(L"[GameBubble Memory] rejected changed database; keeping prior snapshot.\n");
            }
        }
        Sleep(1000);
    }
    return 0;
}

static BOOL gbm_ensure_parent_directory(const WCHAR *file_path)
{
    WCHAR directory[MAX_PATH];
    WCHAR *last;
    SIZE_T i, length;
    DWORD attributes;
    if (!file_path) return FALSE;
    length = wcslen(file_path);
    if (length == 0u || length >= MAX_PATH) return FALSE;
    wcscpy_s(directory, MAX_PATH, file_path);
    last = wcsrchr(directory, L'\\');
    if (!last) last = wcsrchr(directory, L'/');
    if (!last) return FALSE;
    *last = L'\0';
    length = wcslen(directory);
    for (i = 3u; i < length; ++i) {
        if (directory[i] == L'\\' || directory[i] == L'/') {
            WCHAR saved = directory[i];
            directory[i] = L'\0';
            if (directory[0] && !CreateDirectoryW(directory, NULL) &&
                GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
            directory[i] = saved;
        }
    }
    if (!CreateDirectoryW(directory, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    attributes = GetFileAttributesW(directory);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

/* A missing database starts as a valid, fail-closed sentinel GBPM.
 * It contains no eligible patterns or raw samples; training replaces it
 * atomically after complete trace sessions become available. */
static BOOL gbm_init_empty_snapshot(WDNP_GB_MEMORY *m)
{
    if (!m || !m->Path[0]) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    m->Roots = (UINT32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)GBM_ROOT_COUNT * sizeof(UINT32));
    m->Nodes = (GBM_NODE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        sizeof(GBM_NODE));
    if (!m->Roots || !m->Nodes) {
        gbm_free_database_parts(m->Roots, m->Nodes, NULL);
        m->Roots = NULL;
        m->Nodes = NULL;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    ZeroMemory(&m->Header, sizeof(m->Header));
    m->Header.Magic = GBM_MAGIC;
    m->Header.Version = GBM_VERSION;
    m->Header.HeaderBytes = sizeof(GBM_FILE_HEADER);
    m->Header.NodeBytes = sizeof(GBM_NODE);
    m->Header.NodeCount = 0u;
    m->Header.GapSplitUs = m->ConfigGapSplitUs;
    m->Header.MinBursts = m->ConfigMinBursts;
    m->Header.MinSessions = m->ConfigMinSessions;
    m->Header.MaxCvPermille = m->ConfigMaxCvPermille;
    m->Header.RootCount = GBM_ROOT_COUNT;
    m->Header.TrainingSessionCount = 0u;
    m->Header.RawRecordCount = 0u;
    m->Header.RawRecordBytes = 0u;
    m->DatabaseBytes = 0u;
    ZeroMemory(&m->LastWriteTime, sizeof(m->LastWriteTime));
    return TRUE;
}

static BOOL gbm_write_bootstrap_database(WDNP_GB_MEMORY *m)
{
    UINT32 *roots = NULL;
    GBM_NODE sentinel;
    GBM_FILE_HEADER header;
    WCHAR temporary[MAX_PATH];
    HANDLE file = INVALID_HANDLE_VALUE;
    DWORD written;
    SIZE_T root_bytes = (SIZE_T)GBM_ROOT_COUNT * sizeof(UINT32);
    BOOL ok = FALSE;

    if (!m || !m->Path[0]) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (GetFileAttributesW(m->Path) != INVALID_FILE_ATTRIBUTES)
        return TRUE;
    if (!gbm_ensure_parent_directory(m->Path)) return FALSE;
    if (_snwprintf_s(temporary, MAX_PATH, _TRUNCATE,
            L"%ls.bootstrap-%lu.tmp", m->Path,
            (unsigned long)GetCurrentProcessId()) < 0) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return FALSE;
    }

    roots = (UINT32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, root_bytes);
    if (!roots) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    ZeroMemory(&sentinel, sizeof(sentinel));
    ZeroMemory(&header, sizeof(header));
    header.Magic = GBM_MAGIC;
    header.Version = GBM_VERSION;
    header.HeaderBytes = (UINT16)sizeof(header);
    header.NodeBytes = (UINT32)sizeof(GBM_NODE);
    header.NodeCount = 1u;
    header.GapSplitUs = m->ConfigGapSplitUs;
    header.MinBursts = m->ConfigMinBursts;
    header.MinSessions = m->ConfigMinSessions;
    header.MaxCvPermille = m->ConfigMaxCvPermille;
    header.RootCount = GBM_ROOT_COUNT;
    /* One bootstrap generation, not a learned traffic session. */
    header.TrainingSessionCount = 1u;
    header.RawRecordCount = 0u;
    header.RawRecordBytes = 0u;
    header.Crc32 = gbm_crc32_three_parts((const BYTE *)roots, root_bytes,
        (const BYTE *)&sentinel, sizeof(sentinel), NULL, 0u);

    file = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) goto cleanup;
    if (!WriteFile(file, &header, (DWORD)sizeof(header), &written, NULL))
        goto cleanup;
    if (written != (DWORD)sizeof(header)) {
        SetLastError(ERROR_WRITE_FAULT);
        goto cleanup;
    }
    if (!WriteFile(file, roots, (DWORD)root_bytes, &written, NULL))
        goto cleanup;
    if (written != (DWORD)root_bytes) {
        SetLastError(ERROR_WRITE_FAULT);
        goto cleanup;
    }
    if (!WriteFile(file, &sentinel, (DWORD)sizeof(sentinel), &written, NULL))
        goto cleanup;
    if (written != (DWORD)sizeof(sentinel)) {
        SetLastError(ERROR_WRITE_FAULT);
        goto cleanup;
    }
    if (!FlushFileBuffers(file)) goto cleanup;
    CloseHandle(file);
    file = INVALID_HANDLE_VALUE;

    if (MoveFileExW(temporary, m->Path, MOVEFILE_WRITE_THROUGH)) {
        ok = TRUE;
    } else if (GetFileAttributesW(m->Path) != INVALID_FILE_ATTRIBUTES) {
        /* Another process won the first-create race. Keep its database. */
        DeleteFileW(temporary);
        ok = TRUE;
    }
cleanup:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (!ok) DeleteFileW(temporary);
    HeapFree(GetProcessHeap(), 0, roots);
    return ok;
}

static BOOL gbm_file_exists(const WCHAR *path)
{
    DWORD attributes = path ? GetFileAttributesW(path) : INVALID_FILE_ATTRIBUTES;
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

static BOOL gbm_find_builder(WCHAR builder[MAX_PATH])
{
    WCHAR env[MAX_PATH], module_path[MAX_PATH], search_dir[MAX_PATH];
    WCHAR candidate[MAX_PATH];
    WCHAR *slash;
    DWORD n;
    UINT32 depth;
    HMODULE module = NULL;

    n = GetEnvironmentVariableW(L"NP_GBPM_BUILDER", env, MAX_PATH);
    if (n > 0u && n < MAX_PATH && gbm_file_exists(env)) {
        wcscpy_s(builder, MAX_PATH, env);
        return TRUE;
    }
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)(ULONG_PTR)&WdnpGbMemoryStart, &module))
        return FALSE;
    n = GetModuleFileNameW(module, module_path, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return FALSE;

    slash = wcsrchr(module_path, L'\\');
    if (!slash) return FALSE;
    *slash = L'\0';
    wcscpy_s(search_dir, MAX_PATH, module_path);

    /*
     * The DLL may be deployed several levels below the repository root
     * (for example dll\\x64\\Release). Search each ancestor instead of
     * assuming a fixed output-directory depth.
     */
    for (depth = 0u; depth < 8u; ++depth) {
        if (_snwprintf_s(candidate, MAX_PATH, _TRUNCATE,
                L"%ls\\tools\\gbmem_rebuild.py", search_dir) >= 0 &&
            gbm_file_exists(candidate)) {
            wcscpy_s(builder, MAX_PATH, candidate);
            return TRUE;
        }
        slash = wcsrchr(search_dir, L'\\');
        if (!slash || slash == search_dir ||
            (slash == search_dir + 2 && search_dir[1] == L':'))
            break;
        *slash = L'\0';
    }
    return FALSE;
}

static BOOL gbm_command_append_quoted(WCHAR *command, SIZE_T capacity,
                                      SIZE_T *used, const WCHAR *value)
{
    SIZE_T length;
    if (!command || !used || !value) return FALSE;
    length = wcslen(value);
    if (*used + length + 3u + (*used != 0u ? 1u : 0u) >= capacity) return FALSE;
    if (*used != 0u) command[(*used)++] = L' ';
    command[(*used)++] = L'"';
    CopyMemory(command + *used, value, length * sizeof(WCHAR));
    *used += length;
    command[(*used)++] = L'"';
    command[*used] = L'\0';
    return TRUE;
}

#pragma pack(push, 1)
typedef struct _GBM_TRACE_FOOTER {
    UINT32 Magic;
    UINT32 Bytes;
    UINT64 RecordsWritten;
    UINT64 RecordsDropped;
} GBM_TRACE_FOOTER;
#pragma pack(pop)

#define GBM_TRACE_FOOTER_MAGIC 0x46544247u
#define GBM_TRACE_HEADER_BYTES 32u
#define GBM_TRACE_RECORD_BYTES 20u

static BOOL gbm_is_primary_trace_name(const WCHAR *name)
{
    SIZE_T length;
    static const WCHAR suffix[] = L".baseline.bin";
    if (!name || _wcsnicmp(name, L"traffic-trace-", 14u) != 0)
        return FALSE;
    length = wcslen(name);
    return length >= _countof(suffix) - 1u &&
        _wcsicmp(name + length - (_countof(suffix) - 1u), suffix) != 0;
}

/* Accept complete-footer, dropped-record and footerless interrupted captures.
 * The write probe below excludes the currently open capture. */
static BOOL gbm_is_complete_trace_file(const WCHAR *path)
{
    HANDLE file, write_probe;
    LARGE_INTEGER size, offset;
    GBM_TRACE_FOOTER footer;
    DWORD read_bytes = 0;
    UINT64 payload;
    BOOL has_footer = FALSE, valid = FALSE;
    if (!path || !path[0]) return FALSE;
    /* The live capture handle is opened GENERIC_WRITE with FILE_SHARE_READ
     * only. A write probe therefore fails with SHARING_VIOLATION while that
     * trace is active, but succeeds for a closed trace killed before footer. */
    write_probe = CreateFileW(path, GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (write_probe == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_SHARING_VIOLATION) return FALSE;
    } else {
        CloseHandle(write_probe);
    }
    file = CreateFileW(path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetFileSizeEx(file, &size) ||
        size.QuadPart < (LONGLONG)(GBM_TRACE_HEADER_BYTES + GBM_TRACE_RECORD_BYTES))
        goto done;
    payload = (UINT64)size.QuadPart - GBM_TRACE_HEADER_BYTES;
    if (payload >= sizeof(footer)) {
        offset.QuadPart = size.QuadPart - sizeof(footer);
        if (SetFilePointerEx(file, offset, NULL, FILE_BEGIN) &&
            ReadFile(file, &footer, sizeof(footer), &read_bytes, NULL) &&
            read_bytes == sizeof(footer) &&
            footer.Magic == GBM_TRACE_FOOTER_MAGIC) {
            has_footer = TRUE;
            if (footer.Bytes != sizeof(footer)) goto done;
            payload -= sizeof(footer);
            if (payload % GBM_TRACE_RECORD_BYTES != 0u ||
                footer.RecordsWritten != payload / GBM_TRACE_RECORD_BYTES)
                goto done;
        }
    }
    /* A missing footer means process termination: recover complete records.
     * RecordsDropped is telemetry loss, not a reason to discard records that
     * were successfully written and can be validated by the Builder. */
    valid = payload / GBM_TRACE_RECORD_BYTES > 0u &&
        (!has_footer || payload % GBM_TRACE_RECORD_BYTES == 0u);
done:
    CloseHandle(file);
    return valid;
}

static UINT32 gbm_append_trace_directory(WCHAR *command, SIZE_T capacity,
    SIZE_T *used, const WCHAR *directory)
{
    WCHAR pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAW data;
    HANDLE find;
    UINT32 count = 0u;
    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE,
            L"%ls\\traffic-trace-*.bin", directory) < 0)
        return UINT32_MAX;
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 0u : UINT32_MAX;
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
            !gbm_is_primary_trace_name(data.cFileName))
            continue;
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\%ls",
                directory, data.cFileName) < 0) {
            count = UINT32_MAX;
            break;
        }
        /* Never submit the currently open ten-minute capture. */
        if (!gbm_is_complete_trace_file(path)) continue;
        if (!gbm_command_append_quoted(command, capacity, used, path)) {
            count = UINT32_MAX;
            break;
        }
        ++count;
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return count;
}

static BOOL gbm_junk_log_contains(const WCHAR *log_path,
                                   const char *filename)
{
    HANDLE file;
    LARGE_INTEGER size;
    char *contents = NULL;
    char needle[MAX_PATH * 4 + 8];
    DWORD read_bytes = 0;
    SIZE_T name_bytes;
    BOOL found = FALSE;
    file = CreateFileW(log_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        size.QuadPart > 16 * 1024 * 1024)
        goto done;
    contents = (char *)HeapAlloc(GetProcessHeap(), 0,
                                  (SIZE_T)size.QuadPart + 1u);
    if (!contents) goto done;
    if (size.QuadPart != 0 &&
        (!ReadFile(file, contents, (DWORD)size.QuadPart, &read_bytes, NULL) ||
         read_bytes != (DWORD)size.QuadPart))
        goto done;
    contents[read_bytes] = '\0';
    name_bytes = strlen(filename);
    if (name_bytes + 3u >= sizeof(needle)) goto done;
    if (_snprintf_s(needle, sizeof(needle), _TRUNCATE,
                    "\n%s\t", filename) < 0)
        goto done;
    found = strstr(contents, needle) != NULL ||
        (read_bytes >= name_bytes + 1u &&
         memcmp(contents, filename, name_bytes) == 0 &&
         contents[name_bytes] == '\t');
done:
    if (contents) HeapFree(GetProcessHeap(), 0, contents);
    CloseHandle(file);
    return found;
}

static BOOL gbm_junk_log_record(const WCHAR *log_path,
                                const WCHAR *filename,
                                UINT64 file_bytes)
{
    char utf8_name[MAX_PATH * 4], line[MAX_PATH * 4 + 96];
    int name_length, line_length;
    DWORD written = 0;
    HANDLE file;
    name_length = WideCharToMultiByte(CP_UTF8, 0, filename, -1,
        utf8_name, (int)sizeof(utf8_name), NULL, NULL);
    if (name_length <= 1) return FALSE;
    if (gbm_junk_log_contains(log_path, utf8_name)) return TRUE;
    line_length = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "%s\t%llu\r\n", utf8_name, (unsigned long long)file_bytes);
    if (line_length <= 0) return FALSE;
    file = CreateFileW(log_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!WriteFile(file, line, (DWORD)line_length, &written, NULL) ||
        written != (DWORD)line_length || !FlushFileBuffers(file)) {
        CloseHandle(file);
        return FALSE;
    }
    CloseHandle(file);
    return TRUE;
}

static const char *gbm_last_three_path_components(const char *path)
{
    const char *p = path + strlen(path);
    UINT32 separators = 0u;
    while (p > path) {
        --p;
        if (*p == '\\' || *p == '/') {
            ++separators;
            if (separators == 3u) return p + 1;
        }
    }
    return path;
}

static BOOL gbm_manifest_has_trace(const WCHAR *manifest_path,
                                    const WCHAR *trace_path)
{
    HANDLE file;
    LARGE_INTEGER size;
    char *contents = NULL, utf8_name[MAX_PATH * 4];
    DWORD read_bytes = 0;
    SIZE_T name_length;
    char *line;
    BOOL found = FALSE;
    int converted;
    converted = WideCharToMultiByte(CP_UTF8, 0, trace_path, -1,
        utf8_name, (int)sizeof(utf8_name), NULL, NULL);
    if (converted <= 1) return FALSE;
    name_length = strlen(utf8_name);
    file = CreateFileW(manifest_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        size.QuadPart > 16 * 1024 * 1024) goto done;
    contents = (char *)HeapAlloc(GetProcessHeap(), 0,
        (SIZE_T)size.QuadPart + 1u);
    if (!contents) goto done;
    if (size.QuadPart != 0 &&
        (!ReadFile(file, contents, (DWORD)size.QuadPart, &read_bytes, NULL) ||
         read_bytes != (DWORD)size.QuadPart)) goto done;
    contents[read_bytes] = '\0';
    line = contents;
    while (*line) {
        char *end = strchr(line, '\n');
        SIZE_T line_bytes = end ? (SIZE_T)(end - line) : strlen(line);
        const char *name = NULL;
        if (line_bytes > 9u && memcmp(line, "consumed\t", 9u) == 0)
            name = line + 9u;
        else if (line_bytes > 9u && memcmp(line, "duplicate\t", 10u) == 0)
            name = line + 10u;
        if (name) {
            const char *tab = (const char *)memchr(name, '\t',
                line_bytes - (SIZE_T)(name - line));
            if (tab) {
                SIZE_T manifest_path_length = (SIZE_T)(tab - name);
                BOOL path_match = manifest_path_length == name_length &&
                    _strnicmp(name, utf8_name, name_length) == 0;
                if (!path_match && manifest_path_length < MAX_PATH * 4u) {
                    char manifest_trace_path[MAX_PATH * 4];
                    char saved_tab = *(char *)tab;
                    memcpy(manifest_trace_path, name, manifest_path_length);
                    manifest_trace_path[manifest_path_length] = '\0';
                    path_match = _stricmp(
                        gbm_last_three_path_components(manifest_trace_path),
                        gbm_last_three_path_components(utf8_name)) == 0;
                    (void)saved_tab;
                }
                if (path_match) {
                    found = TRUE;
                    break;
                }
            }
        }
        if (!end) break;
        line = end + 1;
    }
done:
    if (contents) HeapFree(GetProcessHeap(), 0, contents);
    CloseHandle(file);
    return found;
}


static VOID gbm_log_manifest_mismatch(const WCHAR *directory,
    const WCHAR *manifest_path, const WCHAR *trace_path)
{
    WCHAR status_path[MAX_PATH];
    char manifest_utf8[MAX_PATH * 4], trace_utf8[MAX_PATH * 4];
    char line[MAX_PATH * 8 + 128];
    HANDLE file;
    DWORD written = 0;
    int n;
    if (WideCharToMultiByte(CP_UTF8, 0, manifest_path, -1, manifest_utf8,
            (int)sizeof(manifest_utf8), NULL, NULL) <= 1 ||
        WideCharToMultiByte(CP_UTF8, 0, trace_path, -1, trace_utf8,
            (int)sizeof(trace_utf8), NULL, NULL) <= 1)
        return;
    if (_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", directory) < 0) return;
    n = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "manifest_match_failed manifest=%s trace=%s\r\n",
        manifest_utf8, trace_utf8);
    if (n <= 0) return;
    file = CreateFileW(status_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    (void)WriteFile(file, line, (DWORD)n, &written, NULL);
    CloseHandle(file);
}

static UINT32 gbm_retire_trace_directory(const WCHAR *directory,
                                         const WCHAR *junk_log,
                                         const WCHAR *manifest_path)
{
    WCHAR pattern[MAX_PATH], path[MAX_PATH], csv_path[MAX_PATH];
    WIN32_FIND_DATAW data;
    HANDLE find;
    UINT32 retired = 0u;
    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE,
            L"%ls\\traffic-trace-*.bin", directory) < 0)
        return 0u;
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE) return 0u;
    do {
        HANDLE file;
        LARGE_INTEGER size;
        WCHAR *dot;
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
            !gbm_is_primary_trace_name(data.cFileName))
            continue;
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\%ls",
                directory, data.cFileName) < 0)
            continue;
        if (!gbm_manifest_has_trace(manifest_path, path)) {
            gbm_log_manifest_mismatch(directory, manifest_path, path);
            continue;
        }
        file = CreateFileW(path, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) continue;
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
            CloseHandle(file);
            continue;
        }
        CloseHandle(file);
        if (!gbm_junk_log_record(junk_log, data.cFileName,
                                 (UINT64)size.QuadPart) ||
            !DeleteFileW(path))
            continue;
        wcscpy_s(csv_path, MAX_PATH, path);
        dot = wcsrchr(csv_path, L'.');
        if (dot) wcscpy_s(dot, MAX_PATH - (SIZE_T)(dot - csv_path),
                          L"-baseline.csv");
        ++retired; /* the BIN */
        if (dot && DeleteFileW(csv_path)) ++retired; /* its matching CSV */
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return retired;
}

static UINT32 gbm_retire_completed_traces(const WCHAR *trace_directory,
                                          const WCHAR *archive_directory,
                                          const WCHAR *manifest_path)
{
    WCHAR junk_log[MAX_PATH];
    UINT32 retired;
    if (_snwprintf_s(junk_log, MAX_PATH, _TRUNCATE,
            L"%ls\\traffic-trace-junk.log", trace_directory) < 0)
        return 0u;
    retired = gbm_retire_trace_directory(trace_directory, junk_log, manifest_path);
    if (archive_directory && archive_directory[0])
        retired += gbm_retire_trace_directory(archive_directory, junk_log, manifest_path);
    return retired;
}

static UINT32 gbm_manifest_count(const WCHAR *manifest_path,
                                 const char *kind)
{
    FILE *fp = NULL;
    char line[1024], prefix[32];
    UINT32 count = 0u;
    int n = _snprintf_s(prefix, sizeof(prefix), _TRUNCATE, "%s\t", kind);
    if (n <= 0 || _wfopen_s(&fp, manifest_path, L"rb") != 0 || !fp)
        return 0u;
    while (fgets(line, sizeof(line), fp))
        if (strncmp(line, prefix, (SIZE_T)n) == 0) ++count;
    fclose(fp);
    return count;
}

static VOID gbm_append_builder_command(const WCHAR *trace_directory,
                                      const WCHAR *command)
{
    WCHAR status_path[MAX_PATH];
    char utf8_command[32768];
    char line[32768 + 32];
    HANDLE file;
    DWORD written = 0;
    int converted, length;
    if (!trace_directory || !command ||
        _snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", trace_directory) < 0)
        return;
    converted = WideCharToMultiByte(CP_UTF8, 0, command, -1,
        utf8_command, (int)sizeof(utf8_command), NULL, NULL);
    if (converted <= 1) return;
    length = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "builder_command=%s\r\n", utf8_command);
    if (length <= 0) return;
    file = CreateFileW(status_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    (void)WriteFile(file, line, (DWORD)length, &written, NULL);
    CloseHandle(file);
}


static VOID gbm_append_training_status(const WCHAR *trace_directory,
    const WCHAR *python, const WCHAR *builder, const WCHAR *stderr_path,
    DWORD exit_code, UINT32 consumed, UINT32 deleted, UINT32 eligible)
{
    WCHAR status_path[MAX_PATH];
    char py[MAX_PATH * 4], script[MAX_PATH * 4], error_text[4096];
    char line[8192];
    SYSTEMTIME now;
    HANDLE file, err_file;
    DWORD read_bytes = 0, written = 0;
    int length;
    SIZE_T i;
    py[0] = script[0] = error_text[0] = '\0';
    (void)WideCharToMultiByte(CP_UTF8, 0, python, -1, py,
        (int)sizeof(py), NULL, NULL);
    (void)WideCharToMultiByte(CP_UTF8, 0, builder, -1, script,
        (int)sizeof(script), NULL, NULL);
    err_file = CreateFileW(stderr_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (err_file != INVALID_HANDLE_VALUE) {
        (void)ReadFile(err_file, error_text, (DWORD)sizeof(error_text) - 1u,
                       &read_bytes, NULL);
        error_text[read_bytes] = '\0';
        CloseHandle(err_file);
    }
    for (i = 0; i < read_bytes; ++i)
        if (error_text[i] == '\r' || error_text[i] == '\n' ||
            error_text[i] == '\t') error_text[i] = ' ';
    GetLocalTime(&now);
    if (_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", trace_directory) < 0)
        return;
    length = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "time=%04u-%02u-%02uT%02u:%02u:%02u python=%s builder=%s exit_code=%lu stderr=%s consumed_files=%u deleted_files=%u eligible_nodes=%u\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
        py, script, (unsigned long)exit_code, error_text,
        (unsigned)consumed, (unsigned)deleted, (unsigned)eligible);
    if (length <= 0) return;
    file = CreateFileW(status_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    (void)WriteFile(file, line, (DWORD)length, &written, NULL);
    CloseHandle(file);
}


static VOID gbm_append_training_reason(const WCHAR *trace_directory,
    const char *stage, const char *reason, DWORD error)
{
    WCHAR status_path[MAX_PATH];
    char line[1024];
    SYSTEMTIME now;
    HANDLE file;
    DWORD written = 0u;
    int length;
    if (!trace_directory || !trace_directory[0]) return;
    if (_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", trace_directory) < 0) return;
    GetLocalTime(&now);
    length = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "time=%04u-%02u-%02uT%02u:%02u:%02u training_stage=%s reason=%s error=%lu\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
        stage ? stage : "unknown", reason ? reason : "unspecified",
        (unsigned long)error);
    if (length <= 0) return;
    file = CreateFileW(status_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    (void)WriteFile(file, line, (DWORD)length, &written, NULL);
    CloseHandle(file);
}

#define GBM_STORAGE_CAP_BYTES (512ULL * 1024ULL * 1024ULL)
#define GBM_STORAGE_FILE_LIMIT 4096u
typedef struct _GBM_STORAGE_FILE {
    WCHAR Path[MAX_PATH];
    FILETIME LastWriteTime;
    ULONGLONG Bytes;
} GBM_STORAGE_FILE;

static int __cdecl gbm_compare_storage_age(const void *left, const void *right)
{
    const GBM_STORAGE_FILE *a = (const GBM_STORAGE_FILE *)left;
    const GBM_STORAGE_FILE *b = (const GBM_STORAGE_FILE *)right;
    return CompareFileTime(&a->LastWriteTime, &b->LastWriteTime);
}

static BOOL gbm_is_managed_storage_name(const WCHAR *name)
{
    const WCHAR *extension;
    size_t length;
    if (!name) return FALSE;
    if (gbm_is_primary_trace_name(name)) return TRUE;
    length = wcslen(name);
    if (length < 14u || _wcsnicmp(name, L"traffic-trace-", 14u) != 0)
        return FALSE;
    extension = wcsrchr(name, L'.');
    return extension && _wcsicmp(extension, L".csv") == 0 &&
           length >= 13u &&
           _wcsicmp(name + length - 13u, L"-baseline.csv") == 0;
}

static BOOL gbm_collect_storage_files(const WCHAR *directory,
    GBM_STORAGE_FILE *entries, UINT32 capacity, UINT32 *count,
    ULONGLONG *total, UINT32 depth)
{
    WCHAR pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAW data;
    HANDLE find;
    if (depth > 16u ||
        _snwprintf_s(pattern, MAX_PATH, _TRUNCATE, L"%ls\\*", directory) < 0)
        return FALSE;
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ||
               GetLastError() == ERROR_PATH_NOT_FOUND;
    do {
        ULONGLONG bytes;
        if (wcscmp(data.cFileName, L".") == 0 ||
            wcscmp(data.cFileName, L"..") == 0)
            continue;
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\%ls",
                directory, data.cFileName) < 0) {
            FindClose(find);
            return FALSE;
        }
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
                continue;
            if (!gbm_collect_storage_files(path, entries, capacity, count,
                                           total, depth + 1u)) {
                FindClose(find);
                return FALSE;
            }
            continue;
        }
        /* Only GameBubble GBTR traces and their paired baseline CSVs count
         * toward the quota; arbitrary files are never quota deletion targets. */
        if (!gbm_is_managed_storage_name(data.cFileName))
            continue;
        bytes = ((ULONGLONG)data.nFileSizeHigh << 32) |
                (ULONGLONG)data.nFileSizeLow;
        if ((~(ULONGLONG)0) - *total < bytes) *total = ~(ULONGLONG)0;
        else *total += bytes;
        if (*count >= capacity) {
            FindClose(find);
            return FALSE;
        }
        wcscpy_s(entries[*count].Path, MAX_PATH, path);
        entries[*count].LastWriteTime = data.ftLastWriteTime;
        entries[*count].Bytes = bytes;
        ++(*count);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return TRUE;
}

static VOID gbm_append_quota_status(const WCHAR *trace_directory,
    const WCHAR *path, ULONGLONG bytes)
{
    WCHAR status_path[MAX_PATH];
    char utf8_path[MAX_PATH * 4], line[MAX_PATH * 4 + 128];
    HANDLE file;
    DWORD written = 0;
    int line_bytes;
    SYSTEMTIME now;
    if (WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8_path,
            (int)sizeof(utf8_path), NULL, NULL) <= 1) return;
    if (_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-status.txt", trace_directory) < 0) return;
    GetLocalTime(&now);
    line_bytes = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "time=%04u-%02u-%02uT%02u:%02u:%02u quota_forced_delete=%s bytes=%llu\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
        utf8_path, (unsigned long long)bytes);
    if (line_bytes <= 0) return;
    file = CreateFileW(status_path, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    (void)WriteFile(file, line, (DWORD)line_bytes, &written, NULL);
    CloseHandle(file);
}

static UINT32 gbm_enforce_storage_cap(const WCHAR *trace_directory,
    const WCHAR *database_path, const WCHAR *stderr_path)
{
    GBM_STORAGE_FILE *entries;
    WCHAR status_path[MAX_PATH], junk_path[MAX_PATH];
    UINT32 count = 0u, i, deleted = 0u;
    ULONGLONG total = 0u;
    entries = (GBM_STORAGE_FILE *)HeapAlloc(GetProcessHeap(),
        HEAP_ZERO_MEMORY, sizeof(*entries) * GBM_STORAGE_FILE_LIMIT);
    if (!entries) return 0u;
    if (!gbm_collect_storage_files(trace_directory, entries,
            GBM_STORAGE_FILE_LIMIT, &count, &total, 0u)) {
        HeapFree(GetProcessHeap(), 0, entries);
        return 0u;
    }
    if (total <= GBM_STORAGE_CAP_BYTES) {
        HeapFree(GetProcessHeap(), 0, entries);
        return 0u;
    }
    (void)_snwprintf_s(status_path, MAX_PATH, _TRUNCATE,
        L"%ls\\gbmem-status.txt", trace_directory);
    (void)_snwprintf_s(junk_path, MAX_PATH, _TRUNCATE,
        L"%ls\\traffic-trace-junk.log", trace_directory);
    qsort(entries, count, sizeof(*entries), gbm_compare_storage_age);
    for (i = 0u; i < count && total > GBM_STORAGE_CAP_BYTES; ++i) {
        if (_wcsicmp(entries[i].Path, database_path) == 0 ||
            _wcsicmp(entries[i].Path, status_path) == 0 ||
            _wcsicmp(entries[i].Path, junk_path) == 0 ||
            _wcsicmp(entries[i].Path, stderr_path) == 0)
            continue;
        if (DeleteFileW(entries[i].Path)) {
            WCHAR *base_name = wcsrchr(entries[i].Path, L'\\');
            WCHAR *extension;
            if (!base_name) base_name = entries[i].Path;
            else ++base_name;
            extension = wcsrchr(base_name, L'.');
            if (extension && _wcsicmp(extension, L".bin") == 0 &&
                gbm_is_primary_trace_name(base_name))
                (void)gbm_junk_log_record(junk_path, base_name,
                                          entries[i].Bytes);
            total -= entries[i].Bytes;
            ++deleted;
            gbm_append_quota_status(trace_directory, entries[i].Path,
                                    entries[i].Bytes);
        }
    }
    HeapFree(GetProcessHeap(), 0, entries);
    return deleted;
}

/* Invoked by the 10-minute background worker after a GBTR session closes.
 * It also runs at shutdown, never on the packet path. */
int WdnpGbMemoryTrainFromTraceDirectoryEx(WDNP_GB_MEMORY *m,
    const WCHAR *trace_directory, uint32_t timeout_ms, void *stop_event_arg)
{
    HANDLE stop_event = (HANDLE)stop_event_arg;
    WCHAR python[MAX_PATH], builder[MAX_PATH], archive[MAX_PATH];
    WCHAR candidate_path[MAX_PATH], candidate_sidecar[MAX_PATH], live_sidecar[MAX_PATH];
    WCHAR candidate_manifest[MAX_PATH], quarantine[MAX_PATH], stderr_path[MAX_PATH];
    HANDLE stderr_file = INVALID_HANDLE_VALUE;
    WCHAR command[32768];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    SIZE_T used = 0u;
    DWORD exit_code = ERROR_GEN_FAILURE;
    UINT32 trace_count = 0u, archive_count = 0u, retired_count = 0u;
    BOOL ok = FALSE;
    DWORD wait_result = WAIT_FAILED;
    BOOL cancelled = FALSE;
#define GBM_TRAIN_RETURN(value, stage, reason, error) do { \
    gbm_append_training_reason(trace_directory, stage, reason, error); \
    if (trace_directory && trace_directory[0]) \
        (void)gbm_enforce_storage_cap(trace_directory, m ? m->Path : L"", \
            stderr_path[0] ? stderr_path : L""); \
    return (value); \
} while (0)
    python[0] = builder[0] = archive[0] = L'\0';
    stderr_path[0] = L'\0';
    if (!m || !trace_directory || !trace_directory[0])
        GBM_TRAIN_RETURN(FALSE, "arguments", "invalid-memory-or-trace-directory",
                         ERROR_INVALID_PARAMETER);
    if (!gbm_find_builder(builder)) {
        gbm_set_diagnostic(m, "training-unavailable", "resolve-builder-script",
                           ERROR_FILE_NOT_FOUND);
        WdxControlLogAt(CC_LOG_INFO,
            "[GameBubble Memory] automatic training skipped: gbmem_rebuild.py not found; set NP_GBPM_BUILDER to its full path.\n");
        GBM_TRAIN_RETURN(FALSE, "resolve-builder-script", "builder-not-found", ERROR_FILE_NOT_FOUND);
    }
    if (!SearchPathW(NULL, L"python.exe", NULL, MAX_PATH, python, NULL) &&
        !SearchPathW(NULL, L"py.exe", NULL, MAX_PATH, python, NULL)) {
        gbm_set_diagnostic(m, "training-unavailable", "resolve-python",
                           ERROR_FILE_NOT_FOUND);
        WdxControlLogAt(CC_LOG_ERROR,
            "[GameBubble Memory] automatic training unavailable: neither python.exe nor py.exe is discoverable in PATH.\n");
        GBM_TRAIN_RETURN(FALSE, "resolve-python", "python-not-found", ERROR_FILE_NOT_FOUND);
    }
    if (_snwprintf_s(archive, MAX_PATH, _TRUNCATE,
            L"%ls\\archive", trace_directory) < 0) {
        gbm_set_diagnostic(m, "training-failed", "archive-path-too-long",
                           ERROR_BUFFER_OVERFLOW);
        GBM_TRAIN_RETURN(FALSE, "archive-path", "path-too-long", ERROR_BUFFER_OVERFLOW);
    }
    if (!CreateDirectoryW(archive, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        gbm_set_diagnostic(m, "training-failed", "create-trace-archive",
                           GetLastError());
        GBM_TRAIN_RETURN(FALSE, "create-archive", "CreateDirectoryW-failed", GetLastError());
    }
    if (_snwprintf_s(candidate_path, MAX_PATH, _TRUNCATE,
            L"%ls.training-candidate", m->Path) < 0 ||
        _snwprintf_s(candidate_sidecar, MAX_PATH, _TRUNCATE,
            L"%ls.recovered.json", candidate_path) < 0 ||
        _snwprintf_s(live_sidecar, MAX_PATH, _TRUNCATE,
            L"%ls.recovered.json", m->Path) < 0 ||
        _snwprintf_s(candidate_manifest, MAX_PATH, _TRUNCATE,
            L"%ls.consumed.tsv", candidate_path) < 0 ||
        _snwprintf_s(quarantine, MAX_PATH, _TRUNCATE,
            L"%ls\\quarantine", trace_directory) < 0 ||
        _snwprintf_s(stderr_path, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-builder-stderr.txt", trace_directory) < 0) {
        gbm_set_diagnostic(m, "training-failed", "candidate-path-too-long",
                           ERROR_BUFFER_OVERFLOW);
        GBM_TRAIN_RETURN(FALSE, "candidate-paths", "path-too-long", ERROR_BUFFER_OVERFLOW);
    }
    DeleteFileW(candidate_path);
    DeleteFileW(candidate_sidecar);
    DeleteFileW(candidate_manifest);
    if (!CreateDirectoryW(quarantine, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        gbm_set_diagnostic(m, "training-failed", "create-quarantine", GetLastError());
        GBM_TRAIN_RETURN(FALSE, "create-quarantine", "CreateDirectoryW-failed", GetLastError());
    }
    ZeroMemory(command, sizeof(command));
    if (!gbm_command_append_quoted(command, _countof(command), &used, python) ||
        !gbm_command_append_quoted(command, _countof(command), &used, builder)) {
        gbm_set_diagnostic(m, "training-failed", "command-too-long",
                           ERROR_BUFFER_OVERFLOW);
        GBM_TRAIN_RETURN(FALSE, "build-command", "executable-or-builder-argument-too-long", ERROR_BUFFER_OVERFLOW);
    }
#define GBM_APPEND_TEXT(text) do { \
    int _n = _snwprintf_s(command + used, _countof(command) - used, _TRUNCATE, L"%ls", text); \
    if (_n < 0) goto command_fail; used += (SIZE_T)_n; \
} while (0)
    GBM_APPEND_TEXT(L" --output");
    if (!gbm_command_append_quoted(command, _countof(command), &used, candidate_path))
        goto command_fail;
    {
        WCHAR numeric[64];
        const WCHAR *names[5] = {
            L" --gap-split-us ", L" --min-bursts ",
            L" --min-sessions ", L" --max-cv-permille ",
            L" --decay-permille "
        };
        UINT32 values[5] = { m->ConfigGapSplitUs, m->ConfigMinBursts,
            m->ConfigMinSessions, m->ConfigMaxCvPermille,
            m->ConfigDecayPermille };
        UINT32 i;
        for (i = 0; i < 5u; ++i) {
            int n = _snwprintf_s(numeric, _countof(numeric), _TRUNCATE,
                                 L"%u", (unsigned)values[i]);
            if (n < 0 || used + wcslen(names[i]) + (SIZE_T)n + 1u >= _countof(command))
                goto command_fail;
            wcscpy_s(command + used, _countof(command) - used, names[i]);
            used += wcslen(names[i]);
            wcscpy_s(command + used, _countof(command) - used, numeric);
            used += (SIZE_T)n;
        }
    }
    /* A sentinel-only, fail-closed GBPM is valid before samples accrue. */
    GBM_APPEND_TEXT(L" --require-training-data --consumed-manifest");
    if (!gbm_command_append_quoted(command, _countof(command), &used,
                                   candidate_manifest))
        goto command_fail;
    GBM_APPEND_TEXT(L" --quarantine-directory");
    if (!gbm_command_append_quoted(command, _countof(command), &used, quarantine))
        goto command_fail;

    if (m->HasMergeStats) {
        /* Mergeable GBPM statistics allow incremental training. Scan archive
         * as well as the live directory: an earlier process may have published
         * the model but died before retiring its archived raw traces. The
         * Builder identifies their hashes as already represented and reports
         * them as duplicate entries for safe cleanup. */
        GBM_APPEND_TEXT(L" --merge-database");
        if (!gbm_command_append_quoted(command, _countof(command),
                                       &used, m->Path))
            goto command_fail;
    } else {
        /* One-time migration from a legacy GBPM without mergeable histograms. */
    }
    archive_count = gbm_append_trace_directory(command, _countof(command),
                                                &used, archive);
    if (archive_count == UINT32_MAX) goto command_fail;
    trace_count = gbm_append_trace_directory(command, _countof(command),
                                              &used, trace_directory);
    if (trace_count != UINT32_MAX) trace_count += archive_count;
    if (trace_count == UINT32_MAX) goto command_fail;
    if (trace_count == 0u) {
        gbm_set_diagnostic(m, "waiting-for-traces", "no-trace-files",
                           ERROR_FILE_NOT_FOUND);
        GBM_TRAIN_RETURN(FALSE, "enumerate-traces", "no-trace-files", ERROR_FILE_NOT_FOUND);
    }
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.wShowWindow = SW_HIDE;
    stderr_file = CreateFileW(stderr_path, GENERIC_WRITE, FILE_SHARE_READ,
        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (stderr_file == INVALID_HANDLE_VALUE) {
        gbm_set_diagnostic(m, "training-failed", "create-builder-stderr", GetLastError());
        GBM_TRAIN_RETURN(FALSE, "create-stderr", "CreateFileW-failed", GetLastError());
    }
    if (!SetHandleInformation(stderr_file, HANDLE_FLAG_INHERIT,
                               HANDLE_FLAG_INHERIT)) {
        DWORD error = GetLastError();
        CloseHandle(stderr_file);
        stderr_file = INVALID_HANDLE_VALUE;
        gbm_set_diagnostic(m, "training-failed", "inherit-builder-stderr", error);
        GBM_TRAIN_RETURN(FALSE, "inherit-stderr", "SetHandleInformation-failed", error);
    }
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = stderr_file;
    startup.hStdError = stderr_file;
    gbm_append_builder_command(trace_directory, command);
    if (!CreateProcessW(python, command, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &process)) {
        DWORD error = GetLastError();
        CloseHandle(stderr_file);
        stderr_file = INVALID_HANDLE_VALUE;
        gbm_set_diagnostic(m, "training-failed", "launch-builder", error);
        WdxControlLogAt(CC_LOG_ERROR,
            "[GameBubble Memory] automatic trainer launch failed error=%lu.\n",
            (unsigned long)error);
        gbm_append_training_status(trace_directory, python, builder, stderr_path,
            error, 0u, 0u, 0u);
        GBM_TRAIN_RETURN(FALSE, "launch-builder", "CreateProcessW-failed", error);
    }
    CloseHandle(stderr_file);
    stderr_file = INVALID_HANDLE_VALUE;
    {
        DWORD waited_ms = 0u;
        DWORD limit_ms = timeout_ms ? timeout_ms : 300000u;
        HANDLE waits[2];
        DWORD wait_count = 1u;
        waits[0] = process.hProcess;
        if (stop_event) { waits[1] = stop_event; wait_count = 2u; }
        for (;;) {
            DWORD slice_ms = limit_ms - waited_ms;
            if (slice_ms > 250u) slice_ms = 250u;
            wait_result = WaitForMultipleObjects(wait_count, waits, FALSE, slice_ms);
            if (wait_result == WAIT_OBJECT_0) {
                if (!GetExitCodeProcess(process.hProcess, &exit_code))
                    exit_code = GetLastError();
                break;
            }
            if (stop_event && wait_result == WAIT_OBJECT_0 + 1u) {
                cancelled = TRUE;
                exit_code = ERROR_CANCELLED;
                (void)TerminateProcess(process.hProcess, ERROR_CANCELLED);
                (void)WaitForSingleObject(process.hProcess, 5000u);
                break;
            }
            if (wait_result == WAIT_FAILED) {
                exit_code = GetLastError();
                (void)TerminateProcess(process.hProcess, exit_code);
                (void)WaitForSingleObject(process.hProcess, 5000u);
                break;
            }
            waited_ms += slice_ms;
            if (waited_ms >= limit_ms) {
                exit_code = ERROR_TIMEOUT;
                (void)TerminateProcess(process.hProcess, ERROR_TIMEOUT);
                (void)WaitForSingleObject(process.hProcess, 5000u);
                gbm_set_diagnostic(m, "training-timeout", "wait-for-python-builder", ERROR_TIMEOUT);
                break;
            }
        }
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (exit_code != 0u) {
        DeleteFileW(candidate_path);
        DeleteFileW(candidate_sidecar);
        DeleteFileW(candidate_manifest);
        gbm_set_diagnostic(m, "training-deferred", "builder-rejected-data", exit_code);
        gbm_append_training_status(trace_directory, python, builder, stderr_path,
            exit_code, 0u, 0u, 0u);
        WdxControlLogAt(CC_LOG_INFO,
            "[GameBubble Memory] trainer rejected capture set exit=%lu; previous GBPM left intact.\n",
            (unsigned long)exit_code);
        GBM_TRAIN_RETURN(FALSE, "builder-result",
            cancelled ? "cancelled-for-shutdown" :
            (exit_code == ERROR_TIMEOUT ? "builder-timeout" : "builder-rejected-data"),
            exit_code);
    }
    {
        WDNP_GB_MEMORY candidate;
        UINT32 i, eligible = 0u, pattern_observations = 0u;
        ZeroMemory(&candidate, sizeof(candidate));
        wcscpy_s(candidate.Path, MAX_PATH, candidate_path);
        if (!gbm_load_database(&candidate) ||
            candidate.Header.GapSplitUs != m->ConfigGapSplitUs ||
            candidate.Header.MinBursts != m->ConfigMinBursts ||
            candidate.Header.MinSessions != m->ConfigMinSessions ||
            candidate.Header.MaxCvPermille != m->ConfigMaxCvPermille) {
            gbm_free_database_parts(candidate.Roots, candidate.Nodes,
                                    candidate.RawRecords);
            DeleteFileW(candidate_path);
            DeleteFileW(candidate_sidecar);
            DeleteFileW(candidate_manifest);
            gbm_append_training_status(trace_directory, python, builder,
                stderr_path, exit_code, 0u, 0u, 0u);
            gbm_set_diagnostic(m, "training-failed", "validate-trained-database",
                               ERROR_INVALID_DATA);
            GBM_TRAIN_RETURN(FALSE, "validate-database", "database-invalid-or-config-mismatch", ERROR_INVALID_DATA);
        }
        for (i = 1u; i <= candidate.Header.NodeCount; ++i) {
            if ((candidate.Nodes[i].Flags & GBM_FLAG_ELIGIBLE) != 0u) ++eligible;
            if (UINT32_MAX - pattern_observations < candidate.Nodes[i].SampleCount)
                pattern_observations = UINT32_MAX;
            else
                pattern_observations += candidate.Nodes[i].SampleCount;
        }
        if (pattern_observations == 0u) {
            gbm_free_database_parts(candidate.Roots, candidate.Nodes,
                                    candidate.RawRecords);
            DeleteFileW(candidate_path);
            DeleteFileW(candidate_sidecar);
            DeleteFileW(candidate_manifest);
            gbm_append_training_status(trace_directory, python, builder,
                stderr_path, exit_code, 0u, 0u, eligible);
            gbm_set_diagnostic(m, "training-deferred", "zero-learned-pattern-observations",
                               ERROR_INVALID_DATA);
            GBM_TRAIN_RETURN(FALSE, "validate-database", "zero-learned-pattern-observations", ERROR_INVALID_DATA);
        }
        if (!MoveFileExW(candidate_path, m->Path,
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DWORD publish_error = GetLastError();
            gbm_free_database_parts(candidate.Roots, candidate.Nodes,
                                    candidate.RawRecords);
            DeleteFileW(candidate_path);
            DeleteFileW(candidate_sidecar);
            DeleteFileW(candidate_manifest);
            gbm_append_training_status(trace_directory, python, builder,
                stderr_path, exit_code, 0u, 0u, eligible);
            gbm_set_diagnostic(m, "training-failed", "publish-validated-database",
                               publish_error);
            GBM_TRAIN_RETURN(FALSE, "publish-database", "atomic-replace-failed", publish_error);
        }
        (void)MoveFileExW(candidate_sidecar, live_sidecar,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        {
            UINT32 *old_roots;
            GBM_NODE *old_nodes;
            GBM_RAW_RECORD *old_raw;
            AcquireSRWLockExclusive(&m->DatabaseLock);
            old_roots = m->Roots;
            old_nodes = m->Nodes;
            old_raw = m->RawRecords;
            m->Roots = candidate.Roots;
            m->Nodes = candidate.Nodes;
            m->RawRecords = candidate.RawRecords;
            m->RawRecordCount = candidate.RawRecordCount;
            m->HasMergeStats = candidate.HasMergeStats;
            m->Header = candidate.Header;
            m->DatabaseBytes = candidate.DatabaseBytes;
            candidate.Roots = NULL;
            candidate.Nodes = NULL;
            candidate.RawRecords = NULL;
            if (++m->Generation == 0u) m->Generation = 1u;
            (void)gbm_get_write_time(m->Path, &m->LastWriteTime);
            gbm_set_diagnostic(m, "trained", "validated-and-atomically-published",
                               ERROR_SUCCESS);
            ReleaseSRWLockExclusive(&m->DatabaseLock);
            gbm_free_database_parts(old_roots, old_nodes, old_raw);
            /* Only after the staged model is validated and published may
             * completed source traces leave the live ten-minute directory. */
            retired_count = gbm_retire_completed_traces(
                trace_directory, archive, candidate_manifest);
            gbm_append_training_status(trace_directory, python, builder,
                stderr_path, exit_code,
                gbm_manifest_count(candidate_manifest, "consumed"),
                retired_count, eligible);
            DeleteFileW(candidate_manifest);
            WdxControlLogAt(CC_LOG_INFO,
                "[GameBubble Memory] automatic 10-minute training completed: sessions=%u pattern_observations=%u eligible_nodes=%u retired_files=%u trace_dir=%ls database=%ls\\n",
                (unsigned)m->Header.TrainingSessionCount,
                (unsigned)pattern_observations, (unsigned)eligible,
                (unsigned)retired_count, trace_directory, m->Path);
        }
        ok = TRUE;
    }
    if (ok) {
        (void)gbm_enforce_storage_cap(trace_directory, m->Path, stderr_path);
        gbm_append_training_reason(trace_directory, "complete", "training-published", ERROR_SUCCESS);
    }
    return ok;

command_fail:
    gbm_set_diagnostic(m, "training-failed", "build-command",
                       ERROR_BUFFER_OVERFLOW);
    GBM_TRAIN_RETURN(FALSE, "build-command", "command-construction-failed", ERROR_BUFFER_OVERFLOW);
#undef GBM_APPEND_TEXT
#undef GBM_TRAIN_RETURN
}

int WdnpGbMemoryTrainFromTraceDirectory(WDNP_GB_MEMORY *m,
    const WCHAR *trace_directory)
{
    return WdnpGbMemoryTrainFromTraceDirectoryEx(m, trace_directory,
                                                  300000u, NULL);
}

WDNP_GB_MEMORY *WdnpGbMemoryStart(const char *database_path,
    UINT32 inbound_mode, UINT32 outbound_mode, UINT32 gap_split_us,
    UINT32 min_bursts, UINT32 min_sessions, UINT32 max_cv_permille,
    UINT32 decay_permille)
{
    WDNP_GB_MEMORY *m;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    BOOL loaded = FALSE;
    const char *failure_stage = "allocate";
    gbm_set_diagnostic(NULL, "starting", failure_stage, ERROR_SUCCESS);
    if (decay_permille > 1000u) {
        gbm_set_diagnostic(NULL, "failed", "validate-decay-permille",
                           ERROR_INVALID_PARAMETER);
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    /* Database lifecycle is independent of prediction enablement.
     * Even with both directions disabled, resolve the path and initialize a
     * fail-closed in-memory snapshot when no trained GBPM exists. Never write
     * an empty on-disk database. Packet prediction remains direction-gated. */
    m = (WDNP_GB_MEMORY *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*m));
    if (!m) {
        DWORD error = GetLastError();
        if (error == ERROR_SUCCESS) error = ERROR_NOT_ENOUGH_MEMORY;
        gbm_set_diagnostic(NULL, "failed", failure_stage, error);
        SetLastError(error);
        return NULL;
    }
    InitializeSRWLock(&m->DatabaseLock);
    InitializeSRWLock(&m->DriftLock);
    m->ConfigGapSplitUs = gap_split_us;
    m->ConfigMinBursts = min_bursts;
    m->ConfigMinSessions = min_sessions;
    m->ConfigMaxCvPermille = max_cv_permille;
    m->ConfigDecayPermille = decay_permille;

    failure_stage = "resolve-database-path";
    if (!gbm_resolve_path(database_path, m->Path))
        goto fail;
    {
        WCHAR storage_directory[MAX_PATH];
        WCHAR *separator;
        wcscpy_s(storage_directory, MAX_PATH, m->Path);
        separator = wcsrchr(storage_directory, L'\\');
        if (separator && separator != storage_directory) {
            *separator = L'\0';
            (void)gbm_enforce_storage_cap(storage_directory, m->Path, L"");
        }
    }
    failure_stage = "inspect-database";
    if (GetFileAttributesExW(m->Path, GetFileExInfoStandard, &attributes)) {
        failure_stage = "validate-existing-database";
        loaded = gbm_load_database(m);
        if (!loaded) {
            SetLastError(ERROR_INVALID_DATA);
            goto fail;
        }
    } else {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            failure_stage = "inspect-database-error";
            goto fail;
        }
        failure_stage = "initialize-empty-runtime-snapshot";
        if (!gbm_init_empty_snapshot(m))
            goto fail;
        failure_stage = "create-bootstrap-database";
        if (!gbm_write_bootstrap_database(m)) {
            DWORD bootstrap_error = GetLastError();
            gbm_set_diagnostic(m, "bootstrap-write-failed", failure_stage,
                               bootstrap_error);
            WdxControlLogAt(CC_LOG_ERROR,
                "[GameBubble Memory] bootstrap GBPM creation failed path=%ls error=%lu; in-memory fail-closed snapshot remains active.\n",
                m->Path, (unsigned long)bootstrap_error);
        } else {
            (void)gbm_get_write_time(m->Path, &m->LastWriteTime);
            {
                WIN32_FILE_ATTRIBUTE_DATA file_attributes;
                if (GetFileAttributesExW(m->Path, GetFileExInfoStandard,
                                         &file_attributes))
                    m->DatabaseBytes =
                        ((UINT64)file_attributes.nFileSizeHigh << 32) |
                        (UINT64)file_attributes.nFileSizeLow;
            }
            gbm_set_diagnostic(m, "waiting-for-training-data",
                               "bootstrap-database-created", ERROR_SUCCESS);
        }
        OutputDebugStringW(L"[GameBubble Memory] no trained GBPM exists; using an in-memory fail-closed snapshot until trace training succeeds: ");
        OutputDebugStringW(m->Path);
        OutputDebugStringW(L"\n");
        WdxControlLogAt(CC_LOG_INFO,
            "[GameBubble Memory] no trained database yet; runtime snapshot remains fail-closed: %ls\n",
            m->Path);
    }
    if (loaded) {
        if (m->Header.GapSplitUs != gap_split_us ||
            m->Header.MinBursts != min_bursts ||
            m->Header.MinSessions != min_sessions ||
            m->Header.MaxCvPermille != max_cv_permille) {
            SetLastError(ERROR_INVALID_DATA);
            goto fail;
        }
        (void)gbm_get_write_time(m->Path, &m->LastWriteTime);
        gbm_set_diagnostic(m, "loaded", "validate-existing-database", ERROR_SUCCESS);
        OutputDebugStringW(L"[GameBubble Memory] validated Prefix Trie database loaded: ");
        OutputDebugStringW(m->Path);
        OutputDebugStringW(L"\n");
    }
    m->Generation = 1u;
    if (inbound_mode != 0u || outbound_mode != 0u) {
        failure_stage = "create-reload-thread";
        m->ReloadThread = CreateThread(NULL, 0, gbm_reload_thread, m, 0, NULL);
        if (m->ReloadThread) {
            SetThreadPriority(m->ReloadThread, THREAD_PRIORITY_BELOW_NORMAL);
        } else {
            OutputDebugStringA("[GameBubble Memory] hot-reload worker unavailable; loaded snapshot remains active.\n");
        }
    }
    return m;

fail:
    {
        DWORD error = GetLastError();
        char message[512];
        if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
        gbm_set_diagnostic(m, "failed", failure_stage, error);
        _snprintf_s(message, sizeof(message), _TRUNCATE,
            "[GameBubble Memory] startup failed stage=%s error=%lu path=%ls\n",
            failure_stage, (unsigned long)error, m->Path);
        OutputDebugStringA(message);
        WdxControlLogAt(CC_LOG_ERROR, "%s", message);
    }
    gbm_free_database_parts(m->Roots, m->Nodes, m->RawRecords);
    HeapFree(GetProcessHeap(), 0, m);
    return NULL;
}


VOID WdnpGbMemoryStop(WDNP_GB_MEMORY *m)
{
    if (!m) return;
    InterlockedExchange(&m->ReloadStop, 1);
    if (m->ReloadThread) {
        WaitForSingleObject(m->ReloadThread, INFINITE);
        CloseHandle(m->ReloadThread);
        m->ReloadThread = NULL;
    }
    AcquireSRWLockExclusive(&m->DatabaseLock);
    gbm_free_database_parts(m->Roots, m->Nodes, m->RawRecords);
    m->Roots = NULL;
    m->Nodes = NULL;
    m->RawRecords = NULL;
    ReleaseSRWLockExclusive(&m->DatabaseLock);
    HeapFree(GetProcessHeap(), 0, m);
}

static WDNP_GB_MEMORY_DRIFT_STATE *gbm_drift_state_get(
    WDNP_GB_MEMORY *m, const WDNP_GB_MEMORY_FLOW *flow)
{
    UINT32 start, probe;
    if (!m || !flow) return NULL;
    start = (UINT32)(((uintptr_t)flow >> 4) & (GBM_DRIFT_STATE_SLOTS - 1u));
    for (probe = 0u; probe < GBM_DRIFT_STATE_SLOTS; ++probe) {
        GBM_DRIFT_STATE_SLOT *slot =
            &m->DriftStates[(start + probe) & (GBM_DRIFT_STATE_SLOTS - 1u)];
        const WDNP_GB_MEMORY_FLOW *owner =
            (const WDNP_GB_MEMORY_FLOW *)InterlockedCompareExchangePointer(
                (PVOID volatile *)&slot->Owner, NULL, NULL);
        if (owner == flow)
            return &slot->State;
        if (owner == NULL) {
            AcquireSRWLockExclusive(&m->DriftLock);
            owner = (const WDNP_GB_MEMORY_FLOW *)InterlockedCompareExchangePointer(
                (PVOID volatile *)&slot->Owner, NULL, NULL);
            if (owner == NULL) {
                ZeroMemory(&slot->State, sizeof(slot->State));
                InterlockedExchangePointer((PVOID volatile *)&slot->Owner,
                                            (PVOID)flow);
                ReleaseSRWLockExclusive(&m->DriftLock);
                return &slot->State;
            }
            if (owner == flow) {
                ReleaseSRWLockExclusive(&m->DriftLock);
                return &slot->State;
            }
            ReleaseSRWLockExclusive(&m->DriftLock);
        }
    }
    return NULL;
}

BOOL WdnpGbMemoryIsDriftShadow(WDNP_GB_MEMORY *m,
                                  WDNP_GB_MEMORY_FLOW *f, BOOL enabled)
{
    WDNP_GB_MEMORY_DRIFT_STATE *state;
    BOOL active;
    if (!enabled) return FALSE;
    if (!m || !f) return TRUE;
    AcquireSRWLockShared(&m->DatabaseLock);
    state = gbm_drift_state_get(m, f);
    active = (state == NULL || state->DriftGuardActive != 0u);
    ReleaseSRWLockShared(&m->DatabaseLock);
    return active;
}

VOID WdnpGbMemoryObserveEx(WDNP_GB_MEMORY *m, WDNP_GB_MEMORY_FLOW *f,
                         UINT8 direction, UINT8 protocol,
                         UINT32 packet_size, UINT64 timestamp_us,
                         UINT32 logic, UINT64 base_interval_us,
                         BOOL drift_guard_enabled, BOOL drift_score_valid)
{
    UINT64 gap = 0;
    UINT32 node_index = 0, root_index, search_depth, current_index;
    UINT32 drift_flags = 0u;
    WDNP_GB_MEMORY_DRIFT_STATE *drift_state = NULL;
    GBM_NODE *node;
    BOOL new_burst = FALSE, cooldown_this_packet = FALSE;
    if (!m || !f || direction > 1u || logic > 3u || timestamp_us == 0u)
        return;
    AcquireSRWLockShared(&m->DatabaseLock);
    drift_state = gbm_drift_state_get(m, f);
    if (!drift_state) {
        InterlockedIncrement64(&m->Fallbacks[logic][direction]);
        ReleaseSRWLockShared(&m->DatabaseLock);
        return;
    }
    if (f->LastTimestampUs == 0u)
        ZeroMemory(drift_state, sizeof(*drift_state));
    if (f->DatabaseGeneration != m->Generation) {
        f->LastTimestampUs = 0u;
        f->PredictedIntervalUs = 0u;
        f->PredictedDeadlineUs = 0u;
        f->IncumbentDeadlineUs = 0u;
        f->CurrentNode = 0u;
        f->PacketIndex = 0u;
        f->ConsecutiveMisses = 0u;
        f->LastP10Us = f->LastP90Us = 0u;
        f->CooldownPackets = 0u;
        f->MemoryOverrideActive = 0u;
        ZeroMemory(drift_state, sizeof(*drift_state));
        f->DatabaseGeneration = m->Generation;
    }
    if (f->LastTimestampUs != 0u && drift_state->LastLogic != (UINT8)logic) {
        /* The previous base forecast belongs to another selector. Keep the
         * per-flow shadow countdown, but restart the paired error window. */
        drift_score_valid = FALSE;
        drift_state->DriftSamples = 0u;
        drift_state->DriftMemoryErrorSumUs = 0u;
        drift_state->DriftBaseErrorSumUs = 0u;
    }
    drift_state->LastLogic = (UINT8)logic;
    cooldown_this_packet = (f->CooldownPackets != 0u);
    if (cooldown_this_packet) --f->CooldownPackets;
    InterlockedIncrement64(&m->Lookups[logic][direction]);
    if (!m->Roots || !m->Nodes) {
        drift_flags = WdnpGbMemoryDriftObserveStep(drift_state,
            f->PredictedIntervalUs, 0u, 0u, 0, drift_guard_enabled);
        if ((drift_flags & WDNP_GBM_DRIFT_FLAG_ACTIVATED) != 0u)
            InterlockedIncrement64(&m->DriftGuardActivations[logic][direction]);
        if ((drift_flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) != 0u)
            InterlockedIncrement64(&m->DriftGuardShadowedPackets[logic][direction]);
        InterlockedIncrement64(&m->Fallbacks[logic][direction]);
        ReleaseSRWLockShared(&m->DatabaseLock);
        return;
    }

    if (f->LastTimestampUs != 0u) {
        if (timestamp_us <= f->LastTimestampUs ||
            timestamp_us - f->LastTimestampUs > m->Header.GapSplitUs ||
            f->LastDirection != direction || f->LastProtocol != protocol) {
            new_burst = TRUE;
        } else {
            gap = timestamp_us - f->LastTimestampUs;
            if (f->PredictedIntervalUs != 0u) {
                if (gap >= f->LastP10Us && gap <= f->LastP90Us) {
                    InterlockedIncrement64(&m->Hits[logic][direction]);
                    f->ConsecutiveMisses = 0u;
                } else {
                    InterlockedIncrement64(&m->Misses[logic][direction]);
                    if (f->ConsecutiveMisses < 2u) ++f->ConsecutiveMisses;
                    if (f->ConsecutiveMisses >= 2u &&
                        f->CooldownPackets == 0u) {
                        f->CooldownPackets = 32u;
                        cooldown_this_packet = TRUE;
                        f->ConsecutiveMisses = 0u;
                        InterlockedIncrement64(&m->DisabledBursts[logic][direction]);
                    }
                }
            }
        }
    } else {
        new_burst = TRUE;
    }

    /* The comparison consumes the previous memory and base forecasts before
     * either is cleared. Idle/new-burst packets only advance the 256-packet
     * countdown; they never enter the 16-sample error window. */
    drift_flags = WdnpGbMemoryDriftObserveStep(drift_state,
        f->PredictedIntervalUs, gap, base_interval_us,
        drift_score_valid && !new_burst, drift_guard_enabled);
    if ((drift_flags & WDNP_GBM_DRIFT_FLAG_ACTIVATED) != 0u)
        InterlockedIncrement64(&m->DriftGuardActivations[logic][direction]);
    if ((drift_flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) != 0u)
        InterlockedIncrement64(&m->DriftGuardShadowedPackets[logic][direction]);

    if (new_burst) {
        f->MemoryOverrideActive = 0u;
        f->CurrentNode = 0u;
        f->PacketIndex = 0u;
        f->ConsecutiveMisses = 0u;
        f->PredictedIntervalUs = 0u;
        f->PredictedDeadlineUs = 0u;
        f->IncumbentDeadlineUs = 0u;
        drift_state->ShadowBlendedDeadlineUs = 0u;
        drift_state->DriftMemoryErrorSumUs = 0u;
        drift_state->DriftBaseErrorSumUs = 0u;
        drift_state->DriftSamples = 0u;
    }

    /* Miss accounting used the previous prediction above. Never carry a
       stale deadline through an ineligible node or an active cooldown. */
    f->PredictedIntervalUs = 0u;
    f->PredictedDeadlineUs = 0u;
    f->LastP10Us = 0u;
    f->LastP90Us = 0u;
    f->IncumbentDeadlineUs = 0u;

    if (f->PacketIndex == 0u) {
        root_index = (((UINT32)direction * 256u + (UINT32)protocol) *
                      WDNP_GBM_SIZE_BUCKETS) + gbm_size_bucket(packet_size);
        node_index = m->Roots[root_index];
    } else if (f->CurrentNode != 0u && gap != 0u) {
        current_index = f->CurrentNode;
        for (search_depth = 0u;
             current_index != 0u &&
             current_index <= m->Header.NodeCount &&
             search_depth < WDNP_GBM_MAX_DEPTH;
             ++search_depth) {
            node = &m->Nodes[current_index];
            node_index = gbm_find_child_with_neighbor_gap_bucket(
                node, gap, packet_size);
            if (node_index != 0u) break;
            current_index = node->SuffixLink;
        }
    }
    if (node_index == 0u) {
        root_index = (((UINT32)direction * 256u + (UINT32)protocol) *
                      WDNP_GBM_SIZE_BUCKETS) + gbm_size_bucket(packet_size);
        node_index = m->Roots[root_index];
    }

    f->LastTimestampUs = timestamp_us;
    f->LastDirection = direction;
    f->LastProtocol = protocol;
    f->PredictedIntervalUs = 0u;
    f->PredictedDeadlineUs = 0u;
    f->LastP10Us = f->LastP90Us = 0u;
    if (node_index == 0u || node_index > m->Header.NodeCount) {
        f->CurrentNode = 0u;
        if (f->PacketIndex < WDNP_GBM_MAX_DEPTH) ++f->PacketIndex;
        InterlockedIncrement64(&m->Fallbacks[logic][direction]);
        ReleaseSRWLockShared(&m->DatabaseLock);
        return;
    }

    f->CurrentNode = node_index;
    if (f->PacketIndex < WDNP_GBM_MAX_DEPTH) ++f->PacketIndex;
    node = &m->Nodes[node_index];
    if ((node->Flags & GBM_FLAG_ELIGIBLE) != 0u &&
        node->P50Us != 0u && !cooldown_this_packet) {
        f->PredictedIntervalUs = node->P50Us;
        f->PredictedDeadlineUs = timestamp_us + (UINT64)node->P50Us;
        f->LastP10Us = node->P10Us;
        f->LastP90Us = node->P90Us;
        InterlockedIncrement64(&m->Matches[logic][direction]);
    } else {
        InterlockedIncrement64(&m->Fallbacks[logic][direction]);
    }
    ReleaseSRWLockShared(&m->DatabaseLock);
}

VOID WdnpGbMemoryObserve(WDNP_GB_MEMORY *m, WDNP_GB_MEMORY_FLOW *f,
                         UINT8 direction, UINT8 protocol,
                         UINT32 packet_size, UINT64 timestamp_us,
                         UINT32 logic)
{
    WdnpGbMemoryObserveEx(m, f, direction, protocol, packet_size,
        timestamp_us, logic, 0u, FALSE, FALSE);
}

UINT64 WdnpGbMemoryApplyDeadlineEx(WDNP_GB_MEMORY *m,
                                  WDNP_GB_MEMORY_FLOW *f,
                                  UINT8 direction, UINT32 logic,
                                  UINT32 mode, BOOL predictive_enabled,
                                  BOOL direction_enabled,
                                  BOOL prediction_allowed,
                                  BOOL cold_arm, UINT32 cold_packets,
                                  UINT32 blend_mode, BOOL drift_guard_enabled,
                                  UINT64 now_us,
                                  UINT64 incumbent_deadline_us)
{
    UINT32 flags;
    BOOL cold_eligible, blend_shadow, blend_active;
    UINT64 result = incumbent_deadline_us;
    WDNP_GB_MEMORY_DRIFT_STATE *drift_state = NULL;
    if (f) {
        f->MemoryOverrideActive = 0u;
        f->IncumbentDeadlineUs = incumbent_deadline_us;
    }
    if (!m || !f || direction > 1u || logic > 3u)
        return result;
    if (blend_mode > 2u) blend_mode = 0u;
    blend_shadow = (blend_mode == 1u && logic != 2u);
    blend_active = (blend_mode == 2u && logic != 2u);

    AcquireSRWLockShared(&m->DatabaseLock);
    drift_state = gbm_drift_state_get(m, f);
    if (!drift_state)
        goto done;
    if (f->LastTimestampUs == 0u)
        ZeroMemory(drift_state, sizeof(*drift_state));
    drift_state->ShadowBlendedDeadlineUs = 0u;
    if (!drift_guard_enabled) {
        drift_state->DriftGuardActive = 0u;
        drift_state->DriftShadowPacketsRemaining = 0u;
        drift_state->DriftSamples = 0u;
        drift_state->DriftMemoryErrorSumUs = 0u;
        drift_state->DriftBaseErrorSumUs = 0u;
    }
    if (drift_guard_enabled && drift_state->DriftGuardActive)
        goto done;
    if (f->DatabaseGeneration != m->Generation ||
        (mode != 2u && !(mode == 1u && blend_shadow)) ||
        !predictive_enabled || !direction_enabled ||
        f->CooldownPackets != 0u || f->PredictedDeadlineUs == 0u ||
        f->PredictedDeadlineUs <= now_us || f->CurrentNode == 0u ||
        f->CurrentNode > m->Header.NodeCount ||
        f->PacketIndex > cold_packets)
        goto done;

    flags = m->Nodes[f->CurrentNode].Flags;
    if (((flags & GBM_FLAG_DIRECTION_IN) != 0u) != (direction != 0u) ||
        (flags & GBM_FLAG_ELIGIBLE) == 0u ||
        (flags & (1u << (GBM_FLAG_ACTIVE_LOGIC_SHIFT + logic))) == 0u)
        goto done;

    cold_eligible = (incumbent_deadline_us == 0u);
    if (cold_eligible) {
        if (!cold_arm || logic == 3u || !prediction_allowed)
            goto done;
    } else if (!prediction_allowed) {
        goto done;
    }

    /* Shadow computes and retains the blended candidate without changing the
     * incumbent. Active blends only Logic 0/1/3 deadlines. Logic 2 retains its
     * existing memory behavior and uses the weighted expert portfolio. */
    if (blend_shadow) {
        drift_state->ShadowBlendedDeadlineUs = cold_eligible ?
            f->PredictedDeadlineUs :
            WdnpGbMemoryBlendDeadline(incumbent_deadline_us,
                f->PredictedDeadlineUs, m->Nodes[f->CurrentNode].SampleCount);
        goto done;
    }
    if (mode != 2u)
        goto done;
    if (blend_active && !cold_eligible) {
        result = WdnpGbMemoryBlendDeadline(incumbent_deadline_us,
            f->PredictedDeadlineUs, m->Nodes[f->CurrentNode].SampleCount);
        if (result == incumbent_deadline_us)
            goto done;
    } else {
        result = f->PredictedDeadlineUs;
    }

    f->MemoryOverrideActive = 1u;
    InterlockedIncrement64(&m->Overrides[logic][direction]);

done:
    ReleaseSRWLockShared(&m->DatabaseLock);
    return result;
}

UINT64 WdnpGbMemoryApplyDeadline(WDNP_GB_MEMORY *m,
                                  WDNP_GB_MEMORY_FLOW *f,
                                  UINT8 direction, UINT32 logic,
                                  UINT32 mode, BOOL predictive_enabled,
                                  BOOL direction_enabled,
                                  BOOL prediction_allowed,
                                  BOOL cold_arm, UINT32 cold_packets,
                                  UINT64 now_us,
                                  UINT64 incumbent_deadline_us)
{
    return WdnpGbMemoryApplyDeadlineEx(m, f, direction, logic, mode,
        predictive_enabled, direction_enabled, prediction_allowed,
        cold_arm, cold_packets, 0u, FALSE, now_us, incumbent_deadline_us);
}

UINT32 WdnpGbMemoryGeneration(const WDNP_GB_MEMORY *m)
{
    UINT32 generation;
    if (!m) return 0u;
    AcquireSRWLockShared((PSRWLOCK)&m->DatabaseLock);
    generation = m->Generation;
    ReleaseSRWLockShared((PSRWLOCK)&m->DatabaseLock);
    return generation;
}

char *WdnpGbMemoryStatsJson(const WDNP_GB_MEMORY *m)
{
    char *buf;
    SIZE_T cap = 4096u;
    int n, pos = 0;
    UINT32 logic, direction, node_index;
    UINT64 pattern_observations = 0u;
    if (!m) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap);
    if (!buf) return NULL;
    AcquireSRWLockShared((PSRWLOCK)&m->DatabaseLock);
    if (m->Nodes) {
        for (node_index = 1u; node_index <= m->Header.NodeCount; ++node_index)
            pattern_observations += m->Nodes[node_index].SampleCount;
    }
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{\"database_loaded\":%s,\"node_count\":%u,\"database_bytes\":%llu,"
        "\"training_session_count\":%u,\"pattern_observation_count\":%llu,"
        "\"raw_sample_count\":%u,\"raw_sample_bytes\":%u,"
        "\"gap_split_us\":%u,\"min_bursts\":%u,\"min_sessions\":%u,"
        "\"max_cv_permille\":%u,\"drops\":0,\"directions\":{",
        m->Header.NodeCount != 0u ? "true" : "false",
        (unsigned)m->Header.NodeCount,
        (unsigned long long)m->DatabaseBytes,
        (unsigned)m->Header.TrainingSessionCount,
        (unsigned long long)pattern_observations,
        (unsigned)m->RawRecordCount,
        (unsigned)m->Header.RawRecordBytes,
        (unsigned)m->Header.GapSplitUs,
        (unsigned)m->Header.MinBursts,
        (unsigned)m->Header.MinSessions,
        (unsigned)m->Header.MaxCvPermille);
    if (n < 0) {
        ReleaseSRWLockShared((PSRWLOCK)&m->DatabaseLock);
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    pos = n;
    for (direction = 0; direction < 2u; ++direction) {
        int k = _snprintf_s(buf + pos, cap - (SIZE_T)pos, _TRUNCATE,
            "%s\"%s\":{", direction ? "," : "",
            direction ? "in" : "out");
        if (k < 0) break;
        pos += k;
        for (logic = 0; logic < 4u; ++logic) {
            k = _snprintf_s(buf + pos, cap - (SIZE_T)pos, _TRUNCATE,
                "%s\"logic%u\":{\"lookups\":%lld,\"matches\":%lld,"
                "\"overrides\":%lld,\"hits\":%lld,\"misses\":%lld,"
                "\"fallbacks\":%lld,\"disabled_bursts\":%lld,"
                "\"drift_guard_activations\":%lld,\"drift_guard_shadowed_packets\":%lld}",
                logic ? "," : "", (unsigned)logic,
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Lookups[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Matches[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Overrides[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Hits[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Misses[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->Fallbacks[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->DisabledBursts[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->DriftGuardActivations[logic][direction],0,0),
                (long long)InterlockedCompareExchange64((volatile LONG64 *)&m->DriftGuardShadowedPackets[logic][direction],0,0));
            if (k < 0) break;
            pos += k;
        }
        if (pos < (int)cap - 2) buf[pos++] = '}';
    }
    if (pos < (int)cap - 2) { buf[pos++] = '}'; buf[pos++] = '}'; buf[pos] = '\0'; }
    ReleaseSRWLockShared((PSRWLOCK)&m->DatabaseLock);
    return buf;
}
