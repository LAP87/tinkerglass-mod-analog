#include <assert.h>
#define ODJI_G2_VIDEO0_TEST
#include "../view/g2/g2_display.c"

static uint32_t argb[ODJI_CANVAS_PIXELS];
static uint8_t y[1080][2048], uv[540][2048];
int main(void)
{
    uint32_t seed = 42;
    for (unsigned i = 0; i < ODJI_CANVAS_PIXELS; ++i) {
        seed = seed * 1664525u + 1013904223u;
        argb[i] = 0xff000000u | (seed >> 8);
    }
    memset(y, 7, sizeof y);
    memset(uv, 7, sizeof uv);
    for (unsigned r = 0; r < 360; r += 16)
        g2v_scale_wide_rows(&y[0][0], &uv[0][0], 2048, 2048, argb, r, r+16);
    for (int r = 0; r < 1080; ++r) {
        for (int x = 0; x < 1920; x++) {
            uint32_t c = argb[(r/3)*640+x/3];
            int luma = 47*((c>>16)&255) + 157*((c>>8)&255) + 16*(c&255);
            assert(y[r][x] == 16 + ((luma + 128) >> 8));
        }
        for (int x = 1920; x < 2048; ++x) assert(y[r][x] == 7);
    }
    for (int r = 0; r < 540; ++r) {
        for (int x = 0; x < 1920; x += 2) {
            int red = 0, green = 0, blue = 0;
            for (int j = 0; j < 4; ++j) {
                uint32_t c = argb[(2*(r/3)+j/2)*640+2*(x/6)+j%2];
                red += (c>>16)&255; green += (c>>8)&255; blue += c&255;
            }
            assert(uv[r][x] == 128 + ((56*blue-13*red-43*green+256)>>9));
            assert(uv[r][x+1] == 128 + ((56*red-5*blue-51*green+256)>>9));
        }
        for (int x = 1920; x < 2048; ++x) assert(uv[r][x] == 7);
    }
    puts("1920x1080 NV12 matches scalar reference including stride padding");
}
