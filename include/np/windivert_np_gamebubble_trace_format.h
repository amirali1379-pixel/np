#ifndef WDNP_GAMEBUBBLE_TRACE_FORMAT_H
#define WDNP_GAMEBUBBLE_TRACE_FORMAT_H

#include <stdint.h>

/* Stable on-disk GBTR v1 wire format. Production capture and replay share it. */
#define WDNP_GBTR_MAGIC        0x52544247u
#define WDNP_GBTR_VERSION      1u
#define WDNP_GBTR_FOOTER_MAGIC 0x46544247u

#pragma pack(push, 1)
typedef struct _WDNP_GBTR_HEADER {
    uint32_t Magic;
    uint16_t Version;
    uint16_t HeaderBytes;
    uint32_t RecordBytes;
    uint32_t Flags;
    uint64_t ReservedSalt;
    uint64_t Reserved;
} WDNP_GBTR_HEADER;

typedef struct _WDNP_GBTR_RECORD {
    uint64_t TimestampUs;
    uint32_t FlowId;
    uint32_t PacketSize;
    uint8_t Direction;
    uint8_t Protocol;
    uint16_t Reserved;
} WDNP_GBTR_RECORD;

typedef struct _WDNP_GBTR_FOOTER {
    uint32_t Magic;
    uint32_t Bytes;
    uint64_t RecordsWritten;
    uint64_t RecordsDropped;
} WDNP_GBTR_FOOTER;

typedef struct _WDNP_GBTR_BASELINE_RECORD {
    uint64_t TimestampUs;
    uint32_t FlowId;
    uint64_t DeadlineUs;
    uint8_t Direction;
    uint8_t Logic;
    uint16_t Reserved;
} WDNP_GBTR_BASELINE_RECORD;
#pragma pack(pop)

#endif
