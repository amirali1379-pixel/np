#ifndef DNSMUX_PERSIST_CRC_H
#define DNSMUX_PERSIST_CRC_H

#include <stddef.h>
#include <stdint.h>

/* Reflected CRC-32/ISO-HDLC. Call Update with 0xFFFFFFFF, process each
 * serialized payload block, then call Finalize. */
static inline uint32_t DnsMuxPersistCrc32Update(
    uint32_t crc, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    size_t i;

    if (!bytes && size != 0) return crc;
    for (i = 0; i < size; i++) {
        unsigned int bit;
        crc ^= bytes[i];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static inline uint32_t DnsMuxPersistCrc32Finalize(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFu;
}

static inline uint32_t DnsMuxPersistCrc32(
    const void *data, size_t size)
{
    return DnsMuxPersistCrc32Finalize(
        DnsMuxPersistCrc32Update(0xFFFFFFFFu, data, size));
}

#endif /* DNSMUX_PERSIST_CRC_H */
