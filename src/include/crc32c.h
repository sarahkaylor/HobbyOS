#ifndef CRC32C_H
#define CRC32C_H

#include <stddef.h>
#include <stdint.h>

/*
 * Castagnoli CRC32C (polynomial 0x82F63B78, reflected).
 *
 * Uses the Linux kernel / e2fsprogs raw accumulator convention:
 *   - typical initial seed is ~0u (0xFFFFFFFFu) or a precomputed csum_seed
 *   - NO initial bitwise complement and NO final bitwise complement.
 */
#define EXT4_CRC32C_POLY 0x82F63B78u

uint32_t ext4_crc32c(uint32_t crc, const void *buf, size_t len);

#endif /* CRC32C_H */
