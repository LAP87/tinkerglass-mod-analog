#ifndef G2_RECEIVER_RATE_H
#define G2_RECEIVER_RATE_H
#include <stdint.h>

/* The status writer converts decimal kB/s to MB/s. One byte/ms is one kB/s. */
static inline uint32_t g2_rate_kbytes(uint64_t bytes, uint64_t ms)
{
    return ms ? (uint32_t)(bytes / ms) : 0;
}

/* The first sample can span only part of a second. Use the actual elapsed
 * time and unsigned subtraction so a wrapping publication counter is safe. */
static inline uint32_t g2_rate_fps(uint32_t now, uint32_t prev, uint64_t ms)
{
    return ms ? (uint32_t)(((uint64_t)(now - prev) * 1000 + ms / 2) / ms) : 0;
}
#endif
