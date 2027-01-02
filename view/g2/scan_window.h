#ifndef G2_SCAN_WINDOW_H
#define G2_SCAN_WINDOW_H
#include <stdint.h>

/* Panel timestamps are microseconds. Only the line timing is in ns. */
static inline int g2v_scan_row(uint64_t now_us, uint64_t last_us, uint32_t period_us)
{
    if (!last_us || !period_us || now_us < last_us ||
        now_us - last_us >= 2ULL * period_us) return -1;
    uint64_t ns = ((now_us - last_us) % period_us) * 1000ULL;
    const uint32_t line_ns = 8986u;
    uint32_t line = (uint32_t)(ns / line_ns);
    return line >= 16 && line < 16 + 1080 ? (int)line - 16 : -1;
}

/* Triangle luma touches one extra line above and below each six-line pair.
 * Deferring a whole dirty
 * frame when the scan window touches just one pair can starve every row. */
static inline int g2v_pair_busy(uint32_t pair, int scan)
{
    int top = (int)pair * 6;
    return scan >= 0 && scan + 128 >= top - 1 && scan <= top + 6 + 128;
}

static inline uint32_t g2v_ready_end(const uint64_t *shown, const uint64_t *desired,
                                     uint32_t start, uint32_t count, int scan)
{
    uint32_t end = start;
    while (end < count && end - start < 8 && shown[end] != desired[end] &&
           !g2v_pair_busy(end, scan)) ++end;
    return end;
}
#endif
