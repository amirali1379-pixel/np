#include "gbtr_replay_io.h"
#include "../../include/np/windivert_np_gamebubble_trace_format.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define GBTR_TRACKER_INITIAL_CAPACITY 1024u

struct GBTR_TRACK_ENTRY {
    uint32_t flow_id;
    uint64_t last_timestamp_us;
    uint32_t position_in_burst;
    uint8_t protocol;
    uint8_t direction;
    uint8_t used;
};

static void set_error(char *dst, size_t capacity, const char *message)
{
    if (dst && capacity) {
        (void)snprintf(dst, capacity, "%s", message);
        dst[capacity - 1u] = '\0';
    }
}

static uint64_t tracker_hash(uint32_t flow_id, uint8_t protocol, uint8_t direction)
{
    uint64_t x = ((uint64_t)flow_id << 16) |
                 ((uint64_t)protocol << 8) | (uint64_t)direction;
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

int gbtr_reader_open(GBTR_READER *reader, const char *path,
                     char *error, size_t error_capacity)
{
    long file_bytes;
    uint64_t data_bytes;
    WDNP_GBTR_HEADER header;
    WDNP_GBTR_FOOTER footer;

    if (!reader || !path || !path[0]) {
        set_error(error, error_capacity, "invalid reader/path");
        return 0;
    }
    memset(reader, 0, sizeof(*reader));
    reader->file = fopen(path, "rb");
    if (!reader->file) {
        set_error(error, error_capacity, "cannot open GBTR file");
        return 0;
    }
    if (fseek(reader->file, 0, SEEK_END) != 0 ||
        (file_bytes = ftell(reader->file)) < 0 ||
        fseek(reader->file, 0, SEEK_SET) != 0 ||
        fread(&header, sizeof(header), 1u, reader->file) != 1u) {
        set_error(error, error_capacity, "truncated GBTR header");
        gbtr_reader_close(reader);
        return 0;
    }
    if (header.Magic != WDNP_GBTR_MAGIC ||
        header.Version != WDNP_GBTR_VERSION ||
        header.HeaderBytes < sizeof(header) ||
        header.RecordBytes < sizeof(WDNP_GBTR_RECORD) ||
        header.RecordBytes > 65536u ||
        (uint64_t)file_bytes < (uint64_t)header.HeaderBytes + sizeof(footer)) {
        set_error(error, error_capacity, "unsupported or invalid GBTR v1 header");
        gbtr_reader_close(reader);
        return 0;
    }

    if (fseek(reader->file, (long)((uint64_t)file_bytes - sizeof(footer)), SEEK_SET) != 0 ||
        fread(&footer, sizeof(footer), 1u, reader->file) != 1u ||
        footer.Magic != WDNP_GBTR_FOOTER_MAGIC ||
        footer.Bytes != sizeof(footer)) {
        set_error(error, error_capacity, "missing/invalid GBTR footer");
        gbtr_reader_close(reader);
        return 0;
    }

    data_bytes = (uint64_t)file_bytes - header.HeaderBytes - sizeof(footer);
    if (data_bytes % header.RecordBytes != 0u ||
        footer.RecordsWritten != data_bytes / header.RecordBytes) {
        set_error(error, error_capacity, "GBTR record count/size does not match footer");
        gbtr_reader_close(reader);
        return 0;
    }
    reader->record_bytes = header.RecordBytes;
    reader->record_count = footer.RecordsWritten;
    reader->source_dropped = footer.RecordsDropped;
    if (fseek(reader->file, (long)header.HeaderBytes, SEEK_SET) != 0) {
        set_error(error, error_capacity, "cannot seek to GBTR records");
        gbtr_reader_close(reader);
        return 0;
    }
    return 1;
}

int gbtr_reader_next(GBTR_READER *reader, GBTR_REPLAY_EVENT *event,
                     char *error, size_t error_capacity)
{
    WDNP_GBTR_RECORD record;
    uint32_t extension_bytes;

    if (!reader || !reader->file || !event) {
        set_error(error, error_capacity, "invalid GBTR reader state");
        return -1;
    }
    if (reader->record_index >= reader->record_count)
        return 0;
    if (fread(&record, sizeof(record), 1u, reader->file) != 1u) {
        set_error(error, error_capacity, "truncated GBTR record");
        return -1;
    }
    extension_bytes = reader->record_bytes - (uint32_t)sizeof(record);
    if (extension_bytes && fseek(reader->file, (long)extension_bytes, SEEK_CUR) != 0) {
        set_error(error, error_capacity, "truncated GBTR record extension");
        return -1;
    }
    reader->record_index++;
    if (record.TimestampUs == 0u || record.Direction > 1u || record.Protocol == 0u) {
        set_error(error, error_capacity, "invalid GBTR record timestamp/direction/protocol");
        return -1;
    }
    event->timestamp_us = record.TimestampUs;
    event->flow_id = record.FlowId;
    event->packet_size = record.PacketSize;
    event->direction = record.Direction;
    event->protocol = record.Protocol;
    return 1;
}

void gbtr_reader_close(GBTR_READER *reader)
{
    if (!reader) return;
    if (reader->file) fclose(reader->file);
    memset(reader, 0, sizeof(*reader));
}

static int tracker_rehash(GBTR_TRACKER *tracker, size_t capacity)
{
    GBTR_TRACK_ENTRY *next;
    size_t i;

    next = (GBTR_TRACK_ENTRY *)calloc(capacity, sizeof(*next));
    if (!next) return 0;
    for (i = 0; i < tracker->capacity; ++i) {
        GBTR_TRACK_ENTRY *old = &tracker->entries[i];
        size_t slot;
        if (!old->used) continue;
        slot = (size_t)tracker_hash(old->flow_id, old->protocol, old->direction) &
               (capacity - 1u);
        while (next[slot].used) slot = (slot + 1u) & (capacity - 1u);
        next[slot] = *old;
    }
    free(tracker->entries);
    tracker->entries = next;
    tracker->capacity = capacity;
    return 1;
}

int gbtr_tracker_init(GBTR_TRACKER *tracker)
{
    if (!tracker) return 0;
    memset(tracker, 0, sizeof(*tracker));
    return tracker_rehash(tracker, GBTR_TRACKER_INITIAL_CAPACITY);
}

void gbtr_tracker_destroy(GBTR_TRACKER *tracker)
{
    if (!tracker) return;
    free(tracker->entries);
    memset(tracker, 0, sizeof(*tracker));
}

int gbtr_tracker_accept(GBTR_TRACKER *tracker, const GBTR_REPLAY_EVENT *event,
                        uint64_t idle_reset_us, uint64_t *actual_interval_us,
                        uint32_t *position_in_burst)
{
    size_t slot;
    GBTR_TRACK_ENTRY *entry;
    uint64_t interval = 0u;

    if (!tracker || !event || !actual_interval_us || !position_in_burst ||
        !tracker->entries || event->timestamp_us == 0u || event->direction > 1u) {
        if (tracker) tracker->dropped++;
        return 0;
    }
    if ((tracker->count + 1u) * 10u >= tracker->capacity * 7u) {
        if (tracker->capacity > SIZE_MAX / 2u ||
            !tracker_rehash(tracker, tracker->capacity * 2u))
            return -1;
    }

    slot = (size_t)tracker_hash(event->flow_id, event->protocol, event->direction) &
           (tracker->capacity - 1u);
    while (tracker->entries[slot].used) {
        entry = &tracker->entries[slot];
        if (entry->flow_id == event->flow_id &&
            entry->protocol == event->protocol &&
            entry->direction == event->direction)
            break;
        slot = (slot + 1u) & (tracker->capacity - 1u);
    }
    entry = &tracker->entries[slot];
    if (!entry->used) {
        entry->used = 1u;
        entry->flow_id = event->flow_id;
        entry->protocol = event->protocol;
        entry->direction = event->direction;
        tracker->count++;
        entry->position_in_burst = 1u;
    } else {
        if (event->timestamp_us <= entry->last_timestamp_us) {
            tracker->dropped++;
            return 0;
        }
        interval = event->timestamp_us - entry->last_timestamp_us;
        if (idle_reset_us != 0u && interval >= idle_reset_us)
            entry->position_in_burst = 1u;
        else if (entry->position_in_burst != UINT32_MAX)
            entry->position_in_burst++;
    }
    entry->last_timestamp_us = event->timestamp_us;
    *actual_interval_us = interval;
    *position_in_burst = entry->position_in_burst;
    return 1;
}

uint32_t gbtr_flow_key_ipv4_source(uint32_t flow_id)
{
    /* Preserve all 32 bits. OUT and IN for an id therefore share one Key. */
    return flow_id;
}
