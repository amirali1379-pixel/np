#ifndef TESTS_PORTABLE_GBTR_REPLAY_IO_H
#define TESTS_PORTABLE_GBTR_REPLAY_IO_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct GBTR_REPLAY_EVENT {
    uint64_t timestamp_us;
    uint32_t flow_id;
    uint32_t packet_size;
    uint8_t direction;
    uint8_t protocol;
} GBTR_REPLAY_EVENT;

typedef struct GBTR_READER {
    FILE *file;
    uint32_t record_bytes;
    uint64_t record_count;
    uint64_t record_index;
    uint64_t source_dropped;
} GBTR_READER;

typedef struct GBTR_TRACK_ENTRY GBTR_TRACK_ENTRY;
typedef struct GBTR_TRACKER {
    GBTR_TRACK_ENTRY *entries;
    size_t capacity;
    size_t count;
    uint64_t dropped;
} GBTR_TRACKER;

int gbtr_reader_open(GBTR_READER *reader, const char *path,
                     char *error, size_t error_capacity);
/* 1 = record, 0 = clean EOF, -1 = malformed/truncated input. */
int gbtr_reader_next(GBTR_READER *reader, GBTR_REPLAY_EVENT *event,
                     char *error, size_t error_capacity);
void gbtr_reader_close(GBTR_READER *reader);

int gbtr_tracker_init(GBTR_TRACKER *tracker);
void gbtr_tracker_destroy(GBTR_TRACKER *tracker);
/* OUT and IN use independent monotonic clocks for each (flow_id, protocol). */
int gbtr_tracker_accept(GBTR_TRACKER *tracker, const GBTR_REPLAY_EVENT *event,
                        uint64_t idle_reset_us, uint64_t *actual_interval_us,
                        uint32_t *position_in_burst);
uint32_t gbtr_flow_key_ipv4_source(uint32_t flow_id);

#endif
