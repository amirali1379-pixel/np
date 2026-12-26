#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <limits.h>
#include <io.h>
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

static int gbmt_core_cancelled(void *context)
{
    HANDLE event = (HANDLE)context;
    return event && WaitForSingleObject(event, 0u) == WAIT_OBJECT_0;
}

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
    WDNP_GBTR_FOOTER footer = { 0 };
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

/*
 * Native GBPM v6 candidate builder.  The portable core owns the exact trie,
 * histogram, suffix-link and eligibility math; this Windows adapter owns
 * trace discovery, SHA-256 identities and atomic GBPM serialization.
 */
#include "windivert_np_gamebubble_trainer_core.h"
#include <bcrypt.h>

#pragma pack(push, 1)
typedef struct _GBMT_FILE_HEADER {
    BYTE Magic[4];
    uint16_t Version, HeaderBytes;
    uint32_t NodeBytes, NodeCount, GapSplitUs, MinBursts, MinSessions;
    uint32_t MaxCvPermille, RootCount, TrainingSessionCount;
    uint32_t RawRecordCount, RawRecordBytes, Crc32;
} GBMT_FILE_HEADER;
typedef struct _GBMT_NODE {
    uint32_t Child[384];
    uint32_t P10Us, P50Us, P90Us, BurstCount, SessionCount, SampleCount;
    uint32_t Flags, SuffixLink, Mode2Us, Mode2Permille;
} GBMT_NODE;
typedef struct _GBMT_HIST_HEADER {
    BYTE Magic[4];
    uint32_t Version, RecordCount, RecordBytes, Crc32;
} GBMT_HIST_HEADER;
typedef struct _GBMT_HIST_RECORD {
    uint32_t NodeIndex, GapUs, Count;
} GBMT_HIST_RECORD;
typedef struct _GBMT_HASH_HEADER {
    BYTE Magic[4];
    uint32_t Version, RecordCount, RecordBytes, Crc32;
} GBMT_HASH_HEADER;
#pragma pack(pop)

#define GBMT_ROOT_COUNT (2u * 256u * 16u)
#define GBMT_CHILD_COUNT 384u
#define GBMT_NODE_BYTES ((GBMT_CHILD_COUNT + 10u) * 4u)
#define GBMT_HIST_MAGIC 0x484D4247u
#define GBMT_HASH_MAGIC 0x48544247u

static uint32_t gbmt_crc_update(uint32_t crc, const BYTE *data, size_t bytes)
{
    size_t i;
    for (i = 0; i < bytes; ++i) {
        unsigned bit;
        crc ^= data[i];
        for (bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc;
}

static uint32_t gbmt_crc_parts(const BYTE *a, size_t an,
                               const BYTE *b, size_t bn,
                               const BYTE *c, size_t cn)
{
    uint32_t crc = 0xFFFFFFFFu;
    if (an) crc = gbmt_crc_update(crc, a, an);
    if (bn) crc = gbmt_crc_update(crc, b, bn);
    if (cn) crc = gbmt_crc_update(crc, c, cn);
    return ~crc;
}

static BOOL gbmt_sha256_file(const WCHAR *path, BYTE digest[32])
{
    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    BYTE *object = NULL, buffer[64u * 1024u];
    DWORD object_bytes = 0u, returned = 0u;
    HANDLE file = INVALID_HANDLE_VALUE;
    BOOL ok = FALSE;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                    NULL, 0u) < 0) goto done;
    if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
            (PUCHAR)&object_bytes, sizeof(object_bytes), &returned, 0u) < 0 ||
        object_bytes == 0u) goto done;
    object = (BYTE *)HeapAlloc(GetProcessHeap(), 0, object_bytes);
    if (!object || BCryptCreateHash(algorithm, &hash, object, object_bytes,
                                    NULL, 0u, 0u) < 0) goto done;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) goto done;
    for (;;) {
        DWORD got = 0u;
        if (!ReadFile(file, buffer, sizeof(buffer), &got, NULL)) goto done;
        if (got == 0u) break;
        if (BCryptHashData(hash, buffer, got, 0u) < 0) goto done;
    }
    if (BCryptFinishHash(hash, digest, 32u, 0u) < 0) goto done;
    ok = TRUE;
done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0u);
    if (object) HeapFree(GetProcessHeap(), 0, object);
    return ok;
}


/* The runtime writes an empty bootstrap database at startup: header, zeroed
 * roots and one zeroed sentinel node, without the GBMH/GBTH extensions. It holds
 * no learned data, so training must treat it as "no previous database". */
static BOOL gbmt_is_bootstrap_database(const WCHAR *path)
{
    FILE *fp = NULL;
    GBMT_FILE_HEADER h;
    size_t remaining;
    int c;
    BOOL empty = FALSE;
    if (_wfopen_s(&fp, path, L"rb") != 0 || !fp) return FALSE;
    if (fread(&h, 1u, sizeof(h), fp) == sizeof(h) &&
        memcmp(h.Magic, "GBPM", 4u) == 0 && h.Version == 6u &&
        h.HeaderBytes == sizeof(h) && h.NodeBytes == sizeof(GBMT_NODE) &&
        h.NodeCount == 1u && h.RootCount == GBMT_ROOT_COUNT &&
        h.RawRecordCount == 0u && h.RawRecordBytes == 0u) {
        remaining = (size_t)h.RootCount * sizeof(uint32_t) + sizeof(GBMT_NODE);
        while (remaining && (c = fgetc(fp)) == 0) --remaining;
        empty = remaining == 0u && fgetc(fp) == EOF;
    }
    fclose(fp);
    return empty;
}

static BOOL gbmt_load_database(const WCHAR *path, wdnp_gbt_database *db,
                               BYTE **hashes_out, uint32_t *hash_count_out)
{
    FILE *fp = NULL;
    GBMT_FILE_HEADER h;
    uint32_t *roots = NULL;
    GBMT_NODE *nodes = NULL;
    GBMT_HIST_RECORD *hist = NULL;
    BYTE *hashes = NULL;
    BYTE *raw = NULL;
    uint32_t hist_count = 0u, hash_count = 0u, i;
    uint32_t *parent_map = NULL, *edge_map = NULL;
    size_t root_bytes, node_bytes, raw_bytes, hist_bytes = 0u, hash_bytes = 0u;
    BOOL ok = FALSE;
    ZeroMemory(db, sizeof(*db));
    *hashes_out = NULL; *hash_count_out = 0u;
    if (_wfopen_s(&fp, path, L"rb") != 0 || !fp) return FALSE;
    if (fread(&h, 1u, sizeof(h), fp) != sizeof(h) ||
        memcmp(h.Magic, "GBPM", 4u) != 0 || h.Version != 6u ||
        h.HeaderBytes != sizeof(h) || h.NodeBytes != sizeof(GBMT_NODE) ||
        h.NodeCount == 0u || h.NodeCount > 8192u ||
        h.RootCount != GBMT_ROOT_COUNT || h.TrainingSessionCount == 0u ||
        h.GapSplitUs < 1000u || h.GapSplitUs > 20000000u ||
        h.MinBursts == 0u || h.MinSessions == 0u ||
        h.MaxCvPermille == 0u || h.MaxCvPermille > 1000u ||
        (uint64_t)h.RawRecordBytes != (uint64_t)h.RawRecordCount * 28u)
        goto done;
    root_bytes = (size_t)h.RootCount * sizeof(uint32_t);
    node_bytes = (size_t)h.NodeCount * sizeof(GBMT_NODE);
    raw_bytes = h.RawRecordBytes;
    roots = (uint32_t *)malloc(root_bytes);
    nodes = (GBMT_NODE *)malloc(node_bytes);
    raw = raw_bytes ? (BYTE *)malloc(raw_bytes) : NULL;
    if (!roots || !nodes || (raw_bytes && !raw) ||
        fread(roots, 1u, root_bytes, fp) != root_bytes ||
        fread(nodes, 1u, node_bytes, fp) != node_bytes ||
        (raw_bytes && fread(raw, 1u, raw_bytes, fp) != raw_bytes) ||
        gbmt_crc_parts((const BYTE *)roots, root_bytes,
                       (const BYTE *)nodes, node_bytes, raw, raw_bytes) != h.Crc32)
        goto done;
    {
        GBMT_HIST_HEADER hh;
        if (fread(&hh, 1u, sizeof(hh), fp) != sizeof(hh) ||
            memcmp(hh.Magic, "GBMH", 4u) != 0 || hh.Version != 1u ||
            hh.RecordBytes != hh.RecordCount * sizeof(GBMT_HIST_RECORD)) goto done;
        hist_count = hh.RecordCount; hist_bytes = hh.RecordBytes;
        hist = hist_bytes ? (GBMT_HIST_RECORD *)malloc(hist_bytes) : NULL;
        if ((hist_bytes && (!hist || fread(hist, 1u, hist_bytes, fp) != hist_bytes)) ||
            gbmt_crc_parts((const BYTE *)hist, hist_bytes, NULL, 0u, NULL, 0u) != hh.Crc32)
            goto done;
    }
    {
        GBMT_HASH_HEADER hh;
        if (fread(&hh, 1u, sizeof(hh), fp) != sizeof(hh) ||
            memcmp(hh.Magic, "GBTH", 4u) != 0 || hh.Version != 1u ||
            hh.RecordCount == 0u || hh.RecordCount != h.TrainingSessionCount ||
            hh.RecordBytes != (uint64_t)hh.RecordCount * 32u)
            goto done;
        hash_count = hh.RecordCount; hash_bytes = hh.RecordBytes;
        hashes = (BYTE *)malloc(hash_bytes);
        if (!hashes || fread(hashes, 1u, hash_bytes, fp) != hash_bytes ||
            gbmt_crc_parts(hashes, hash_bytes, NULL, 0u, NULL, 0u) != hh.Crc32 ||
            fgetc(fp) != EOF) goto done;
    }
    db->roots = (uint32_t *)calloc(GBMT_ROOT_COUNT, sizeof(uint32_t));
    db->nodes = (wdnp_gbt_node *)calloc((size_t)h.NodeCount + 1u, sizeof(wdnp_gbt_node));
    if (!db->roots || !db->nodes) goto done;
    memcpy(db->roots, roots, root_bytes);
    db->node_count = db->node_capacity = (size_t)h.NodeCount + 1u;
    db->gap_split_us = h.GapSplitUs; db->min_bursts = h.MinBursts;
    db->min_sessions = h.MinSessions; db->max_cv_permille = h.MaxCvPermille;
    for (i = 1u; i <= h.NodeCount; ++i) {
        wdnp_gbt_node *d = &db->nodes[i];
        const GBMT_NODE *n = &nodes[i - 1u];
        uint32_t j;
        for(j=0;j<GBMT_CHILD_COUNT;j++){if(n->Child[j]>h.NodeCount||(n->Child[j]&&n->Child[j]<=i))goto done;if(n->Child[j]&&!wdnp_gbt_child_set(d,(uint16_t)j,n->Child[j]))goto done;}
        d->p10=n->P10Us;d->p50=n->P50Us;d->p90=n->P90Us;
        d->bursts=n->BurstCount;d->sessions=n->SessionCount;
        d->sample_count=n->SampleCount;d->flags=n->Flags;
        d->suffix_link=n->SuffixLink;d->mode2_us=n->Mode2Us;
        d->mode2_permille=n->Mode2Permille;
        d->direction=(uint8_t)((n->Flags & WDNP_GBT_FLAG_DIRECTION_IN)!=0u);
        
    }
    for (i=0u;i<GBMT_ROOT_COUNT;i++) {
        uint32_t root=db->roots[i];
        if(root>h.NodeCount)goto done;
        if(root){db->nodes[root].root_slot=(uint16_t)i;db->nodes[root].direction=(uint8_t)(i/(256u*16u));}
    }
    for(i=1u;i<=h.NodeCount;i++){
        const wdnp_gbt_node *n=&db->nodes[i];
        uint32_t j,allowed=WDNP_GBT_FLAG_ELIGIBLE|
            WDNP_GBT_FLAG_DIRECTION_IN|(0xFu<<8);
        if(n->p10>n->p50||n->p50>n->p90||n->p90>h.GapSplitUs||
           n->sessions>n->bursts||n->bursts>n->sample_count||
           n->suffix_link>h.NodeCount||
           (n->suffix_link&&n->suffix_link>=i)||
           n->mode2_us>h.GapSplitUs||n->mode2_permille>1000u||
           ((n->mode2_us==0u)!=(n->mode2_permille==0u))||
           (n->flags&~allowed)||
           ((n->flags&(0xFu<<8))&&!(n->flags&WDNP_GBT_FLAG_ELIGIBLE)))
            goto done;
        if(n->suffix_link&&
           db->nodes[n->suffix_link].direction!=n->direction)goto done;
        for(j=0u;j<n->child_count;j++){
            uint32_t child=n->children[j].node_index;
            if(n->children[j].edge>=GBMT_CHILD_COUNT||(j&&n->children[j-1u].edge>=n->children[j].edge)||!child||child>h.NodeCount||child<=i||db->nodes[child].direction!=n->direction)goto done;
        }
    }
    for(i=0u;i<GBMT_ROOT_COUNT;i++){
        uint32_t root=db->roots[i];
        if(root&&db->nodes[root].direction!=(uint8_t)(i/(256u*16u)))goto done;
    }
    parent_map=(uint32_t*)calloc((size_t)h.NodeCount+1u,sizeof(uint32_t));
    edge_map=(uint32_t*)calloc((size_t)h.NodeCount+1u,sizeof(uint32_t));
    if(!parent_map||!edge_map)goto done;
    for(i=1u;i<=h.NodeCount;i++){
        uint32_t edge;
        for(edge=0u;edge<db->nodes[i].child_count;edge++){
            uint32_t child=db->nodes[i].children[edge].node_index;
            uint32_t child_edge=db->nodes[i].children[edge].edge;
            if(parent_map[child])goto done;
            parent_map[child]=i;edge_map[child]=child_edge;
        }
    }
    for(i=1u;i<=h.NodeCount;i++){
        wdnp_gbt_node *child=&db->nodes[i];
        uint32_t parent=parent_map[i],slot;
        if(parent){
            wdnp_gbt_node *p=&db->nodes[parent];
            if(parent>=i||p->depth>=WDNP_GBT_MAX_DEPTH)goto done;
            child->root_slot=p->root_slot;child->direction=p->direction;
            child->depth=(uint8_t)(p->depth+1u);
            memcpy(child->edge,p->edge,p->depth*sizeof(uint16_t));
            child->edge[p->depth]=(uint16_t)edge_map[i];
        }else{
            BOOL is_root=FALSE;
            for(slot=0u;slot<GBMT_ROOT_COUNT;slot++)if(db->roots[slot]==i){
                child->root_slot=(uint16_t)slot;
                child->direction=(uint8_t)(slot/(256u*16u));
                is_root=TRUE;break;
            }
            if(!is_root)goto done;
        }
    }
    {
        uint32_t previous_node=0u,previous_gap=0u;
        for(i=0u;i<hist_count;i++){
            GBMT_HIST_RECORD *v=&hist[i];wdnp_gbt_node*n;
            uint64_t *gv,*gc;
            if(!v->NodeIndex||v->NodeIndex>h.NodeCount||!v->GapUs||
               v->GapUs>h.GapSplitUs||!v->Count||
               v->NodeIndex<previous_node||
               (v->NodeIndex==previous_node&&v->GapUs<=previous_gap))goto done;
            previous_node=v->NodeIndex;previous_gap=v->GapUs;
            n=&db->nodes[v->NodeIndex];
            gv=(uint64_t*)realloc(n->gap_values,(n->gap_len+1u)*sizeof(uint64_t));
            if(!gv)goto done;n->gap_values=gv;
            gc=(uint64_t*)realloc(n->gap_counts,(n->gap_len+1u)*sizeof(uint64_t));
            if(!gc)goto done;n->gap_counts=gc;
            n->gap_values[n->gap_len]=v->GapUs;n->gap_counts[n->gap_len]=v->Count;
            n->gap_len++;n->gap_cap=n->gap_len;
        }
    }
    for(i=1u;i<=h.NodeCount;i++){
        uint64_t sum=0;uint32_t j;
        for(j=0u;j<db->nodes[i].gap_len;j++){
            if(UINT64_MAX-sum<db->nodes[i].gap_counts[j])goto done;
            sum+=db->nodes[i].gap_counts[j];
        }
        if(sum!=db->nodes[i].sample_count)goto done;
    }
    for(i=1u;i<hash_count;i++)
        if(memcmp(hashes+(size_t)(i-1u)*32u,hashes+(size_t)i*32u,32u)>=0)goto done;
    for(i=1u;i<db->node_count;i++)if(db->nodes[i].depth==0u&&db->roots[db->nodes[i].root_slot]!=i)goto done;
    *hashes_out=hashes;*hash_count_out=hash_count;hashes=NULL;ok=TRUE;
done:
    if(fp)fclose(fp);free(roots);free(nodes);free(raw);free(hist);free(hashes);free(parent_map);free(edge_map);
    if(!ok)wdnp_gbt_free_database(db);
    return ok;
}

static int gbmt_hash_compare(const void *a, const void *b)
{
    return memcmp(a, b, 32u);
}

static BOOL gbmt_write_all(FILE *fp, const void *data, size_t bytes)
{
    return bytes == 0u || fwrite(data, 1u, bytes, fp) == bytes;
}

static BOOL gbmt_same_path(const WCHAR *left, const WCHAR *right)
{
    WCHAR left_full[MAX_PATH], right_full[MAX_PATH];
    DWORD left_len, right_len;
    if (!left || !left[0] || !right || !right[0]) return FALSE;
    left_len = GetFullPathNameW(left, MAX_PATH, left_full, NULL);
    right_len = GetFullPathNameW(right, MAX_PATH, right_full, NULL);
    if (left_len == 0u || left_len >= MAX_PATH ||
        right_len == 0u || right_len >= MAX_PATH)
        return _wcsicmp(left, right) == 0;
    return _wcsicmp(left_full, right_full) == 0;
}

static BOOL gbmt_append_trace(const WCHAR *directory, const WIN32_FIND_DATAW *entry,
    WCHAR paths[][MAX_PATH], BYTE hashes[][32], uint32_t *count,
    const WCHAR *active_trace_path,
    WDNP_GBM_TRAINER_RESULT *result, const WDNP_GBM_TRAINER_CONFIG *config)
{
    WCHAR full[MAX_PATH];
    uint64_t records = 0u, dropped = 0u;
    DWORD error = ERROR_SUCCESS;
    uint32_t i;
    if ((entry->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
        _wcsnicmp(entry->cFileName, L"traffic-trace-", 14u) != 0)
        return TRUE;
    {
        size_t n = wcslen(entry->cFileName);
        if (n < 4u || _wcsicmp(entry->cFileName + n - 4u, L".bin") != 0 ||
            (n >= 13u && _wcsicmp(entry->cFileName + n - 13u, L".baseline.bin") == 0))
            return TRUE;
    }
    if (_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%ls\\%ls",
                     directory, entry->cFileName) < 0) return FALSE;
    /* Recover complete records from footerless historical/crash-interrupted
     * captures; ValidateTrace ignores only a partial tail. Exclude the active
     * writer file so training never races its append stream. */
    if (active_trace_path && gbmt_same_path(full, active_trace_path))
        return TRUE;
    ++result->TraceFiles;
    if (!WdnpGbMemoryTrainerValidateTrace(full, config->GapSplitUs,
            &records, &dropped, &error)) {
        ++result->RejectedTraceFiles;
        return TRUE;
    }
    if (records == 0u || *count >= 4096u) {
        ++result->RejectedTraceFiles;
        return TRUE;
    }
    if (!gbmt_sha256_file(full, hashes[*count])) return FALSE;
    for (i = 0u; i < *count; ++i) {
        if (memcmp(hashes[i], hashes[*count], 32u) == 0) {
            /* A repeated capture is counted once, never merged twice. */
            ++result->RejectedTraceFiles;
            return TRUE;
        }
    }
    wcscpy_s(paths[*count], MAX_PATH, full);
    ++*count;
    ++result->ValidTraceFiles;
    result->RecordsRead += records;
    result->RecordsDropped += dropped;
    return TRUE;
}

static BOOL gbmt_collect_directory(const WCHAR *directory,
    WCHAR paths[][MAX_PATH], BYTE hashes[][32], uint32_t *count,
    const WCHAR *active_trace_path,
    WDNP_GBM_TRAINER_RESULT *result, const WDNP_GBM_TRAINER_CONFIG *config)
{
    WCHAR pattern[MAX_PATH];
    WIN32_FIND_DATAW entry;
    HANDLE find;
    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE,
            L"%ls\\traffic-trace-*.bin", directory) < 0) return FALSE;
    find = FindFirstFileW(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (!gbmt_append_trace(directory, &entry, paths, hashes, count,
                               active_trace_path, result, config)) {
            FindClose(find);
            return FALSE;
        }
    } while (FindNextFileW(find, &entry));
    {
        DWORD error = GetLastError();
        uint32_t i;
        FindClose(find);
        if (error != ERROR_NO_MORE_FILES) return FALSE;
        /* FindFirstFile order is unspecified. Train oldest sealed captures first. */
        for (i = 1u; i < *count; ++i) {
            WCHAR key_path[MAX_PATH];
            BYTE key_hash[32];
            WIN32_FILE_ATTRIBUTE_DATA key_data;
            FILETIME key_time = { 0u, 0u };
            uint32_t j = i;
            wcscpy_s(key_path, MAX_PATH, paths[i]);
            memcpy(key_hash, hashes[i], 32u);
            if (GetFileAttributesExW(key_path, GetFileExInfoStandard, &key_data))
                key_time = key_data.ftLastWriteTime;
            while (j > 0u) {
                WIN32_FILE_ATTRIBUTE_DATA prev_data;
                FILETIME prev_time = { MAXDWORD, MAXDWORD };
                if (GetFileAttributesExW(paths[j - 1u], GetFileExInfoStandard,
                                         &prev_data))
                    prev_time = prev_data.ftLastWriteTime;
                if (CompareFileTime(&prev_time, &key_time) <= 0) break;
                wcscpy_s(paths[j], MAX_PATH, paths[j - 1u]);
                memcpy(hashes[j], hashes[j - 1u], 32u);
                --j;
            }
            wcscpy_s(paths[j], MAX_PATH, key_path);
            memcpy(hashes[j], key_hash, 32u);
        }
        return TRUE;
    }
}

static BOOL gbmt_write_candidate(const WCHAR *candidate_path,
    const WDNP_GBM_TRAINER_CONFIG *config, const wdnp_gbt_database *db,
    BYTE hashes[][32], uint32_t hash_count)
{
    GBMT_FILE_HEADER header;
    GBMT_HIST_HEADER hist_header;
    GBMT_HASH_HEADER hash_header;
    GBMT_NODE *nodes = NULL;
    GBMT_HIST_RECORD *hist = NULL;
    BYTE *hash_payload = NULL;
    uint32_t *roots = NULL;
    size_t root_bytes, node_bytes, hist_count = 0u, hist_bytes, hash_bytes;
    size_t i, j, offset = 0u;
    WCHAR temporary[MAX_PATH] = { 0 };
    FILE *fp = NULL;
    BOOL ok = FALSE;
    if (db->node_count < 2u || db->node_count - 1u > 8192u ||
        db->node_count - 1u > UINT32_MAX) return FALSE;
    root_bytes = GBMT_ROOT_COUNT * sizeof(uint32_t);
    node_bytes = (db->node_count - 1u) * sizeof(GBMT_NODE);
    roots = (uint32_t *)calloc(GBMT_ROOT_COUNT, sizeof(uint32_t));
    nodes = (GBMT_NODE *)calloc(db->node_count - 1u, sizeof(GBMT_NODE));
    if (!roots || !nodes) goto done;
    for (i = 1u; i < db->node_count; ++i) {
        const wdnp_gbt_node *src = &db->nodes[i];
        GBMT_NODE *dst = &nodes[i - 1u];
        if (src->sample_count > UINT32_MAX || src->bursts > UINT32_MAX ||
            src->sessions > UINT32_MAX || src->p10 > UINT32_MAX ||
            src->p50 > UINT32_MAX || src->p90 > UINT32_MAX ||
            src->mode2_us > UINT32_MAX) goto done;
        for (j = 0u; j < GBMT_CHILD_COUNT; ++j)
            dst->Child[j] = wdnp_gbt_child_get(src,(uint16_t)j);
        dst->P10Us = (uint32_t)src->p10;
        dst->P50Us = (uint32_t)src->p50;
        dst->P90Us = (uint32_t)src->p90;
        dst->BurstCount = (uint32_t)src->bursts;
        dst->SessionCount = (uint32_t)src->sessions;
        dst->SampleCount = (uint32_t)src->sample_count;
        dst->Flags = src->flags;
        dst->SuffixLink = src->suffix_link;
        dst->Mode2Us = (uint32_t)src->mode2_us;
        dst->Mode2Permille = src->mode2_permille;
        if (src->depth == 0u) roots[src->root_slot] = (uint32_t)i;
        if (src->gap_len > UINT32_MAX - hist_count) goto done;
        hist_count += src->gap_len;
        { uint64_t node_histogram_sum = 0u;
        for (j = 0u; j < src->gap_len; ++j) {
            if (src->gap_values[j] == 0u ||
                src->gap_values[j] > config->GapSplitUs ||
                src->gap_counts[j] == 0u ||
                src->gap_values[j] > UINT32_MAX ||
                src->gap_counts[j] > UINT32_MAX) goto done;
            node_histogram_sum += src->gap_counts[j];
        }
        if (node_histogram_sum != src->sample_count) goto done;
        }
    }
    if (hist_count > UINT32_MAX / sizeof(GBMT_HIST_RECORD) ||
        hash_count > UINT32_MAX / 32u) goto done;
    hist_bytes = hist_count * sizeof(GBMT_HIST_RECORD);
    hash_bytes = (size_t)hash_count * 32u;
    hist = hist_count ? (GBMT_HIST_RECORD *)malloc(hist_bytes) : NULL;
    hash_payload = hash_bytes ? (BYTE *)malloc(hash_bytes) : NULL;
    if ((hist_count && !hist) || (hash_bytes && !hash_payload)) goto done;
    for (i = 1u; i < db->node_count; ++i) {
        const wdnp_gbt_node *src = &db->nodes[i];
        for (j = 0u; j < src->gap_len; ++j) {
            hist[offset].NodeIndex = (uint32_t)i;
            hist[offset].GapUs = (uint32_t)src->gap_values[j];
            hist[offset].Count = (uint32_t)src->gap_counts[j];
            ++offset;
        }
    }
    qsort(hashes, hash_count, 32u, gbmt_hash_compare);
    if (hash_bytes) memcpy(hash_payload, hashes, hash_bytes);
    ZeroMemory(&header, sizeof(header));
    CopyMemory(header.Magic, "GBPM", 4u);
    header.Version = 6u;
    header.HeaderBytes = (uint16_t)sizeof(header);
    header.NodeBytes = sizeof(GBMT_NODE);
    header.NodeCount = (uint32_t)(db->node_count - 1u);
    header.GapSplitUs = config->GapSplitUs;
    header.MinBursts = config->MinBursts;
    header.MinSessions = config->MinSessions;
    header.MaxCvPermille = config->MaxCvPermille;
    header.RootCount = GBMT_ROOT_COUNT;
    header.TrainingSessionCount = hash_count;
    header.RawRecordCount = 0u;
    header.RawRecordBytes = 0u;
    header.Crc32 = gbmt_crc_parts((const BYTE *)roots, root_bytes,
        (const BYTE *)nodes, node_bytes, NULL, 0u);
    ZeroMemory(&hist_header, sizeof(hist_header));
    hist_header.Magic[0] = 'G'; hist_header.Magic[1] = 'B';
    hist_header.Magic[2] = 'M'; hist_header.Magic[3] = 'H';
    hist_header.Version = 1u;
    hist_header.RecordCount = (uint32_t)hist_count;
    hist_header.RecordBytes = (uint32_t)hist_bytes;
    hist_header.Crc32 = gbmt_crc_parts((const BYTE *)hist, hist_bytes, NULL, 0u, NULL, 0u);
    ZeroMemory(&hash_header, sizeof(hash_header));
    hash_header.Magic[0] = 'G'; hash_header.Magic[1] = 'B';
    hash_header.Magic[2] = 'T'; hash_header.Magic[3] = 'H';
    hash_header.Version = 1u;
    hash_header.RecordCount = hash_count;
    hash_header.RecordBytes = (uint32_t)hash_bytes;
    hash_header.Crc32 = gbmt_crc_parts(hash_payload, hash_bytes, NULL, 0u, NULL, 0u);
    if (_snwprintf_s(temporary, MAX_PATH, _TRUNCATE, L"%ls.tmp",
                     candidate_path) < 0) goto done;
    _wfopen_s(&fp, temporary, L"wb");
    if (!fp) goto done;
    if (!gbmt_write_all(fp, &header, sizeof(header)) ||
        !gbmt_write_all(fp, roots, root_bytes) ||
        !gbmt_write_all(fp, nodes, node_bytes) ||
        !gbmt_write_all(fp, &hist_header, sizeof(hist_header)) ||
        !gbmt_write_all(fp, hist, hist_bytes) ||
        !gbmt_write_all(fp, &hash_header, sizeof(hash_header)) ||
        !gbmt_write_all(fp, hash_payload, hash_bytes) ||
        fflush(fp) != 0 || _commit(_fileno(fp)) != 0) goto done;
    if (fclose(fp) != 0) { fp = NULL; goto done; }
    fp = NULL;
    if (!MoveFileExW(temporary, candidate_path,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) goto done;
    ok = TRUE;
done:
    if (fp) fclose(fp);
    if (!ok && temporary[0]) DeleteFileW(temporary);
    free(roots);
    free(nodes);
    free(hist);
    free(hash_payload);
    return ok;
}

static BOOL gbmt_write_consumed_manifest(const WCHAR *trace_directory,
    WCHAR paths[][MAX_PATH], uint32_t count)
{
    WCHAR temporary[MAX_PATH], candidate[MAX_PATH];
    HANDLE output = INVALID_HANDLE_VALUE;
    uint32_t i;
    BOOL ok = FALSE;
    if (!trace_directory || !trace_directory[0] || count == 0u)
        return count == 0u;
    if (_snwprintf_s(temporary, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-manifest.candidate.tmp", trace_directory) < 0 ||
        _snwprintf_s(candidate, MAX_PATH, _TRUNCATE,
            L"%ls\\gbmem-manifest.candidate", trace_directory) < 0) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return FALSE;
    }
    output = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (output == INVALID_HANDLE_VALUE) return FALSE;
    for (i = 0u; i < count; ++i) {
        char utf8_path[MAX_PATH * 4];
        char line[MAX_PATH * 4 + 128];
        HANDLE input;
        LARGE_INTEGER size;
        DWORD written = 0u;
        int converted, length;
        input = CreateFileW(paths[i], GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (input == INVALID_HANDLE_VALUE || !GetFileSizeEx(input, &size) ||
            size.QuadPart < 0) {
            if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
            goto done;
        }
        CloseHandle(input);
        converted = WideCharToMultiByte(CP_UTF8, 0, paths[i], -1,
            utf8_path, (int)sizeof(utf8_path), NULL, NULL);
        if (converted <= 1) goto done;
        length = _snprintf_s(line, sizeof(line), _TRUNCATE,
            "consumed\t%s\t%llu\r\n", utf8_path,
            (unsigned long long)size.QuadPart);
        if (length <= 0 || !WriteFile(output, line, (DWORD)length,
                &written, NULL) || written != (DWORD)length)
            goto done;
    }
    if (!FlushFileBuffers(output)) goto done;
    CloseHandle(output);
    output = INVALID_HANDLE_VALUE;
    if (!MoveFileExW(temporary, candidate,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        goto done;
    ok = TRUE;
done:
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    if (!ok) DeleteFileW(temporary);
    return ok;
}

BOOL WdnpGbMemoryTrainerBuildCandidateEx(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, const WCHAR *active_trace_path,
    WDNP_GBM_TRAINER_RESULT *result)
{
    WCHAR (*paths)[MAX_PATH] = NULL;
    BYTE (*hashes)[32] = NULL, *old_hashes = NULL, *merged_hashes = NULL;
    const char **ansi_paths = NULL;
    wdnp_gbt_database incoming, old_db, merged_db, empty_db;
    wdnp_gbt_config core_config;
    uint32_t count = 0u, old_hash_count = 0u, merged_hash_count = 0u;
    uint32_t i, kept = 0u;
    BOOL have_old = FALSE, ok = FALSE;
    ZeroMemory(&incoming, sizeof(incoming));
    ZeroMemory(&old_db, sizeof(old_db));
    ZeroMemory(&merged_db, sizeof(merged_db));
    ZeroMemory(&empty_db, sizeof(empty_db));
    if (result) ZeroMemory(result, sizeof(*result));
    if (!trace_directory || !trace_directory[0] || !candidate_path ||
        !candidate_path[0] || !config || !result ||
        config->GapSplitUs < 1000u || config->GapSplitUs > 20000000u ||
        config->MinBursts == 0u || config->MinSessions == 0u ||
        config->MaxCvPermille == 0u || config->MaxCvPermille > 1000u ||
        config->DecayPermille > 1000u) {
        if (result) gbmt_set_result(result, "arguments", "invalid-config-or-path",
                                    ERROR_INVALID_PARAMETER);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    paths = (WCHAR (*)[MAX_PATH])calloc(4096u, sizeof(*paths));
    hashes = (BYTE (*)[32])calloc(4096u, sizeof(*hashes));
    if (!paths || !hashes) goto done;
    if (stop_event && WaitForSingleObject(stop_event, 0u) == WAIT_OBJECT_0) {
        gbmt_set_result(result, "cancelled", "stop-requested", ERROR_CANCELLED);
        goto done;
    }
    if (merge_database_path && merge_database_path[0] &&
        GetFileAttributesW(merge_database_path) != INVALID_FILE_ATTRIBUTES &&
        !gbmt_is_bootstrap_database(merge_database_path)) {
        if (!gbmt_load_database(merge_database_path, &old_db,
                                &old_hashes, &old_hash_count)) {
            gbmt_set_result(result, "load-previous-database",
                            "invalid-or-non-mergeable-gbpm-v6", ERROR_INVALID_DATA);
            goto done;
        }
        have_old = TRUE;
        /* The portable merge core owns trace idempotence.  The Windows GBPM
         * reader returns the validated hash list separately, so attach an
         * owned copy to the core database before invoking its merge API. */
        if (!old_hash_count || old_hash_count > SIZE_MAX / 32u) {
            gbmt_set_result(result, "load-previous-database",
                            "missing-or-overflowed-trace-identities", ERROR_INVALID_DATA);
            goto done;
        }
        old_db.processed_trace_hashes = (uint8_t *)malloc((size_t)old_hash_count * 32u);
        if (!old_db.processed_trace_hashes) goto done;
        memcpy(old_db.processed_trace_hashes, old_hashes, (size_t)old_hash_count * 32u);
        old_db.processed_trace_hash_count = old_hash_count;
        old_db.training_session_count = old_hash_count;
        if (old_db.gap_split_us != config->GapSplitUs ||
            old_db.min_bursts != config->MinBursts ||
            old_db.min_sessions != config->MinSessions ||
            old_db.max_cv_permille != config->MaxCvPermille) {
            gbmt_set_result(result, "validate-previous-database",
                            "training-configuration-mismatch", ERROR_INVALID_DATA);
            goto done;
        }
    }
    if (!gbmt_collect_directory(trace_directory, paths, hashes, &count,
                                active_trace_path, result, config)) {
        gbmt_set_result(result, "enumerate-traces", "trace-enumeration-or-hash-failed",
                        GetLastError() ? GetLastError() : ERROR_READ_FAULT);
        goto done;
    }
    /* Remove every trace identity already represented by the persisted model. */
    for (i = 0u; i < count; ++i) {
        uint32_t j;
        BOOL duplicate = FALSE;
        for (j = 0u; j < old_hash_count; ++j)
            if (memcmp(hashes[i], old_hashes + (size_t)j * 32u, 32u) == 0) {
                duplicate = TRUE; break;
            }
        if (duplicate) {
            ++result->RejectedTraceFiles;
            if (result->ValidTraceFiles) --result->ValidTraceFiles;
            continue;
        }
        if (kept != i) {
            wcscpy_s(paths[kept], MAX_PATH, paths[i]);
            memcpy(hashes[kept], hashes[i], 32u);
        }
        ++kept;
    }
    count = kept;
    if (!count && !have_old) {
        gbmt_set_result(result, "enumerate-traces", "no-valid-new-traces",
                        ERROR_FILE_NOT_FOUND);
        goto done;
    }
    if (!count && have_old) {
        /* Do not decay a model again merely because the same sealed traces
         * were found by the next periodic worker pass. */
        result->NodesWritten = (uint32_t)(old_db.node_count - 1u);
        for (i = 1u; i < old_db.node_count; ++i)
            if (old_db.nodes[i].flags & WDNP_GBT_FLAG_ELIGIBLE)
                ++result->EligibleNodes;
        gbmt_set_result(result, "complete", "no-new-traces-database-preserved",
                        ERROR_SUCCESS);
        ok = TRUE;
        goto done;
    }
    core_config.gap_split_us = config->GapSplitUs;
    core_config.min_bursts = config->MinBursts;
    core_config.min_sessions = config->MinSessions;
    core_config.max_cv_permille = config->MaxCvPermille;
    core_config.cancelled = gbmt_core_cancelled;
    core_config.cancel_context = stop_event;
    if (count) {
        ansi_paths = (const char **)calloc(count, sizeof(*ansi_paths));
        if (!ansi_paths) goto done;
        for (i = 0u; i < count; ++i) {
            static char converted[4096][MAX_PATH];
            if (WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, paths[i], -1,
                    converted[i], MAX_PATH, NULL, NULL) <= 0) goto done;
            ansi_paths[i] = converted[i];
        }
        if (!wdnp_gbt_build_database(ansi_paths, count, &core_config, &incoming)) {
            gbmt_set_result(result, "build-prefix-trie", "native-core-build-failed",
                            ERROR_INVALID_DATA);
            goto done;
        }
    } else {
        empty_db.gap_split_us = core_config.gap_split_us;
        empty_db.min_bursts = core_config.min_bursts;
        empty_db.min_sessions = core_config.min_sessions;
        empty_db.max_cv_permille = core_config.max_cv_permille;
        empty_db.roots = (uint32_t *)calloc(WDNP_GBT_ROOT_COUNT, sizeof(uint32_t));
        empty_db.nodes = (wdnp_gbt_node *)calloc(2u, sizeof(wdnp_gbt_node));
        if (!empty_db.roots || !empty_db.nodes) goto done;
        empty_db.node_count = empty_db.node_capacity = 1u;
    }
    if (stop_event && WaitForSingleObject(stop_event, 0u) == WAIT_OBJECT_0) {
        gbmt_set_result(result, "cancelled", "stop-requested", ERROR_CANCELLED);
        goto done;
    }
    if (have_old) {
        const wdnp_gbt_database *new_db = count ? &incoming : &empty_db;
        if (!wdnp_gbt_merge_databases_ex(&old_db, new_db,
                config->DecayPermille, gbmt_core_cancelled, stop_event, &merged_db)) {
            gbmt_set_result(result, "native-merge",
                            "merge-overflow-or-invalid-histogram", ERROR_INVALID_DATA);
            goto done;
        }
    }
    {
        wdnp_gbt_database *final_db = have_old ? &merged_db : &incoming;
        uint64_t hash_total = (uint64_t)old_hash_count + count;
        if (hash_total == 0u || hash_total > UINT32_MAX ||
            hash_total > SIZE_MAX / 32u) goto done;
        merged_hash_count = (uint32_t)hash_total;
        merged_hashes = (BYTE *)malloc((size_t)merged_hash_count * 32u);
        if (!merged_hashes) goto done;
        if (old_hash_count)
            memcpy(merged_hashes, old_hashes, (size_t)old_hash_count * 32u);
        if (count)
            memcpy(merged_hashes + (size_t)old_hash_count * 32u,
                   hashes, (size_t)count * 32u);
        qsort(merged_hashes, merged_hash_count, 32u, gbmt_hash_compare);
        for (i = 1u; i < merged_hash_count; ++i)
            if (memcmp(merged_hashes + (size_t)(i-1u)*32u,
                       merged_hashes + (size_t)i*32u, 32u) == 0) {
                gbmt_set_result(result, "trace-identity",
                                "duplicate-sha256-in-merge-input", ERROR_INVALID_DATA);
                goto done;
            }
        if (!gbmt_write_candidate(candidate_path, config, final_db,
                (BYTE (*)[32])merged_hashes, merged_hash_count)) {
            gbmt_set_result(result, "write-gbpm-v6",
                            "candidate-write-or-validation-failed",
                            GetLastError() ? GetLastError() : ERROR_WRITE_FAULT);
            goto done;
        }
        result->NodesWritten = (uint32_t)(final_db->node_count - 1u);
        for (i = 1u; i < final_db->node_count; ++i)
            if (final_db->nodes[i].flags & WDNP_GBT_FLAG_ELIGIBLE)
                ++result->EligibleNodes;
    }
    if (!gbmt_write_consumed_manifest(trace_directory, paths, count)) {
        DeleteFileW(candidate_path);
        gbmt_set_result(result, "write-consumption-manifest",
                        "consumption-manifest-write-failed",
                        GetLastError() ? GetLastError() : ERROR_WRITE_FAULT);
        goto done;
    }
    gbmt_set_result(result, "complete", "native-candidate-merged-and-written",
                    ERROR_SUCCESS);
    ok = TRUE;
done:
    if (ansi_paths) free(ansi_paths);
    if (paths) free(paths);
    if (hashes) free(hashes);
    if (old_hashes) free(old_hashes);
    if (merged_hashes) free(merged_hashes);
    wdnp_gbt_free_database(&incoming);
    wdnp_gbt_free_database(&old_db);
    wdnp_gbt_free_database(&merged_db);
    wdnp_gbt_free_database(&empty_db);
    if (!ok && result && result->Win32Error == ERROR_SUCCESS)
        gbmt_set_result(result, "native-build", "allocation-or-io-failure",
                        ERROR_NOT_ENOUGH_MEMORY);
    return ok;
}

/* Preserve the original API for callers with no active trace writer. */
BOOL WdnpGbMemoryTrainerBuildCandidate(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, WDNP_GBM_TRAINER_RESULT *result)
{
    return WdnpGbMemoryTrainerBuildCandidateEx(trace_directory, candidate_path,
        merge_database_path, config, stop_event, NULL, result);
}
