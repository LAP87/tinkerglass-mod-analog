#include <assert.h>
#include <stdio.h>
#include "../view/g2/scan_window.h"

int main(void)
{
    assert(g2v_pair_busy(50, 171));
    assert(!g2v_pair_busy(50, 170));
    assert(g2v_pair_busy(50, 434));
    assert(!g2v_pair_busy(50, 435));
    const uint64_t v = (1ULL << 32) - 500;
    assert(g2v_scan_row(v, 0, 9992) == -1);
    assert(g2v_scan_row(v, v, 0) == -1);
    assert(g2v_scan_row(v-1, v, 9992) == -1);
    assert(g2v_scan_row(v+143, v, 9992) == -1);
    assert(g2v_scan_row(v+144, v, 9992) == 0);
    assert(g2v_scan_row(v+9848, v, 9992) == 1079);
    assert(g2v_scan_row(v+9849, v, 9992) == -1);
    assert(g2v_scan_row(v+9992+144, v, 9992) == 0);
    assert(g2v_scan_row(v+19984+144, v, 9992) == -1);
    for (unsigned us = 0; us < 9992; ++us) {
        uint64_t shown[180] = {0}, desired[180];
        for (int k = 0; k < 180; ++k) desired[k] = k%5 ? 1 : 0;
        for (int pass = 0; pass < 2; pass++) {
            int scan = g2v_scan_row(v + us + pass * 4996, v, 9992);
            for (unsigned k = 0; k < 180;) {
                unsigned end = g2v_ready_end(shown, desired, k, 180, scan);
                if (k == end) { ++k; continue; }
                assert(end <= 180 && end-k <= 8);
                for (; k < end; ++k) {
                    assert(shown[k] != desired[k]);
                    assert(scan < 0 || (int)(k*6)+6 < scan-128 || (int)(k*6)-1 > scan+128);
                    shown[k] = desired[k];
                }
            }
        }
        for (int k = 0; k < 180; ++k) assert(shown[k] == desired[k]);
    }
    puts("scan guard and deferred writes passed for 9992 start phases");
    return 0;
}
