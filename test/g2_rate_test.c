#include <assert.h>
#include "../view/g2/receiver_rate.h"

int main(void)
{
    assert(g2_rate_kbytes(15360000, 1000) == 15360);
    assert(g2_rate_kbytes(2760000, 200) == 13800);
    assert(g2_rate_kbytes(30720000, 1000) / 2 == 15360);
    assert(g2_rate_kbytes(1, 0) == 0);
    assert(g2_rate_fps(12, 0, 200) == 60);
    assert(g2_rate_fps(139, 79, 1001) == 60);
    assert(g2_rate_fps(230, 170, 1200) == 50);
    assert(g2_rate_fps(4, UINT32_MAX - 5, 200) == 50);
    assert(g2_rate_fps(42, 42, 1000) == 0);
    assert(g2_rate_fps(12, 0, 0) == 0);
    return 0;
}
