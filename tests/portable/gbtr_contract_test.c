#define _POSIX_C_SOURCE 200809L
#include "gbtr_replay_io.h"
#include "../../include/np/windivert_np_gamebubble_trace_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int write_fixture(const char *path)
{
    static const GBTR_REPLAY_EVENT records[] = {
        {1000u, 55u, 90u, 0u, 17u},
        {1000u, 55u, 90u, 1u, 17u},
        {2000u, 55u, 100u, 0u, 17u},
        {2000u, 55u, 100u, 0u, 17u},
        {1500u, 55u, 100u, 0u, 17u},
        {15000u, 55u, 120u, 0u, 17u},
        {1200u, 66u, 88u, 0u, 17u}
    };
    FILE *file = fopen(path, "wb");
    WDNP_GBTR_HEADER header;
    WDNP_GBTR_FOOTER footer;
    size_t i;
    if (!file) return 0;
    memset(&header, 0, sizeof(header));
    header.Magic = WDNP_GBTR_MAGIC;
    header.Version = WDNP_GBTR_VERSION;
    header.HeaderBytes = (uint16_t)sizeof(header);
    header.RecordBytes = (uint32_t)sizeof(WDNP_GBTR_RECORD);
    if (fwrite(&header, sizeof(header), 1u, file) != 1u) {
        fclose(file);
        return 0;
    }
    for (i = 0; i < sizeof(records) / sizeof(records[0]); ++i) {
        WDNP_GBTR_RECORD row;
        memset(&row, 0, sizeof(row));
        row.TimestampUs = records[i].timestamp_us;
        row.FlowId = records[i].flow_id;
        row.PacketSize = records[i].packet_size;
        row.Direction = records[i].direction;
        row.Protocol = records[i].protocol;
        if (fwrite(&row, sizeof(row), 1u, file) != 1u) {
            fclose(file);
            return 0;
        }
    }
    memset(&footer, 0, sizeof(footer));
    footer.Magic = WDNP_GBTR_FOOTER_MAGIC;
    footer.Bytes = (uint32_t)sizeof(footer);
    footer.RecordsWritten = sizeof(records) / sizeof(records[0]);
    if (fwrite(&footer, sizeof(footer), 1u, file) != 1u) {
        fclose(file);
        return 0;
    }
    return fclose(file) == 0;
}

int main(void)
{
    char path[] = "/tmp/gbtr-contract-XXXXXX";
    char error[160] = {0};
    int descriptor = mkstemp(path);
    GBTR_READER reader;
    GBTR_TRACKER tracker;
    GBTR_REPLAY_EVENT event;
    uint64_t actual = 0u;
    uint32_t position = 0u;
    uint64_t accepted = 0u;
    int next;

    if (descriptor < 0) {
        puts("FAIL: mkstemp");
        return 1;
    }
    close(descriptor);
    if (!write_fixture(path)) {
        puts("FAIL: fixture write");
        unlink(path);
        return 1;
    }
    if (sizeof(WDNP_GBTR_HEADER) != 32u ||
        sizeof(WDNP_GBTR_RECORD) != 20u ||
        sizeof(WDNP_GBTR_FOOTER) != 24u) {
        puts("FAIL: GBTR v1 wire sizes changed");
        unlink(path);
        return 1;
    }
    if (!gbtr_reader_open(&reader, path, error, sizeof(error))) {
        printf("FAIL: reader open: %s\n", error);
        unlink(path);
        return 1;
    }
    if (!gbtr_tracker_init(&tracker)) {
        puts("FAIL: tracker init");
        gbtr_reader_close(&reader);
        unlink(path);
        return 1;
    }

    while ((next = gbtr_reader_next(&reader, &event, error, sizeof(error))) > 0) {
        int accepted_row = gbtr_tracker_accept(&tracker, &event, 5000u,
                                                &actual, &position);
        if (accepted_row < 0) {
            puts("FAIL: tracker allocation");
            gbtr_tracker_destroy(&tracker);
            gbtr_reader_close(&reader);
            unlink(path);
            return 1;
        }
        if (accepted_row) {
            accepted++;
            if (event.flow_id == 55u && event.direction == 0u &&
                event.timestamp_us == 1000u && (actual != 0u || position != 1u)) {
                puts("FAIL: first OUT sample");
                gbtr_tracker_destroy(&tracker);
                gbtr_reader_close(&reader);
                unlink(path);
                return 1;
            }
            if (event.flow_id == 55u && event.direction == 1u &&
                (actual != 0u || position != 1u)) {
                puts("FAIL: IN clock was not independent from OUT");
                gbtr_tracker_destroy(&tracker);
                gbtr_reader_close(&reader);
                unlink(path);
                return 1;
            }
            if (event.flow_id == 55u && event.direction == 0u &&
                event.timestamp_us == 15000u &&
                (actual != 13000u || position != 1u)) {
                puts("FAIL: idle burst position reset");
                gbtr_tracker_destroy(&tracker);
                gbtr_reader_close(&reader);
                unlink(path);
                return 1;
            }
        }
    }
    if (next < 0) {
        printf("FAIL: reader next: %s\n", error);
        gbtr_tracker_destroy(&tracker);
        gbtr_reader_close(&reader);
        unlink(path);
        return 1;
    }
    if (reader.record_count != 7u || reader.source_dropped != 0u ||
        accepted != 5u || tracker.dropped != 2u) {
        printf("FAIL: records=%llu accepted=%llu dropped=%llu\n",
            (unsigned long long)reader.record_count,
            (unsigned long long)accepted,
            (unsigned long long)tracker.dropped);
        gbtr_tracker_destroy(&tracker);
        gbtr_reader_close(&reader);
        unlink(path);
        return 1;
    }
    if (gbtr_flow_key_ipv4_source(55u) == gbtr_flow_key_ipv4_source(56u) ||
        gbtr_flow_key_ipv4_source(0xFFFFFFFFu) != 0xFFFFFFFFu) {
        puts("FAIL: flow-id mapping truncates or aliases");
        gbtr_tracker_destroy(&tracker);
        gbtr_reader_close(&reader);
        unlink(path);
        return 1;
    }

    gbtr_tracker_destroy(&tracker);
    gbtr_reader_close(&reader);
    unlink(path);
    printf("PASS: GBTR v1 parser, 32-bit flow-id identity, per-direction clocks, duplicate/regression drops (accepted=%llu dropped=2)\n",
           (unsigned long long)accepted);
    return 0;
}
