#include <assert.h>
#define ODJI_G2_VIDEO0_TEST
#include "../view/g2/g2_display.c"

static uint32_t argb[ODJI_CANVAS_PIXELS];
static uint8_t y[1080][2048], uv[540][2048];
static unsigned avg(unsigned a, unsigned b) { return (a + b + 1) / 2; }
static unsigned luma(int r, int x)
{
    uint32_t c = argb[r*640+x];
    unsigned value = 47*((c>>16)&255) + 157*((c>>8)&255) + 16*(c&255);
    return 16 + ((value + 128) >> 8);
}
static unsigned horizontal(int r, int x)
{
    int col = x / 3, next = col + x % 3 - 1;
    unsigned c = luma(r, col);
    if (next < 0 || next >= 640 || next == col) return c;
    unsigned half = avg(c, luma(r, next));
    return avg(avg(c, half), half);
}
static unsigned expected(int r, int x)
{
    int row = r / 3, next = row + r % 3 - 1;
    unsigned c = horizontal(row, x);
    if (next < 0 || next >= 360 || next == row) return c;
    return avg(c, avg(c, horizontal(next, x)));
}

int main(void)
{
    uint32_t seed = 42;
    for (unsigned i = 0; i < ODJI_CANVAS_PIXELS; ++i) {
        seed = seed * 1664525u + 1013904223u;
        argb[i] = 0xff000000u | (seed >> 8);
    }
    memset(y, 7, sizeof y);
    memset(uv, 7, sizeof uv);
    /* A single odd request expands to its pair and one luma row at each edge. */
    g2v_scale_3x_nv12_rows(y[0], uv[0], 2048, 2048, argb, 17, 18);
    for (int r = 0; r < 1080; r++)
        for (int x = 0; x < 1920; x++)
            assert(y[r][x] == (r >= 47 && r <= 54 ? expected(r,x) : 7));
    for (int r = 0; r < 540; r++)
        if (r < 24 || r >= 27)
            for (int x = 0; x < 1920; x++) assert(uv[r][x] == 7);
    for (unsigned r = 0; r < 360; r += 16)
        g2v_scale_3x_nv12_rows(y[0], uv[0], 2048, 2048, argb, r, r+16);
    for (int r = 0; r < 1080; ++r) {
        for (int x = 0; x < 1920; x++) {
            assert(y[r][x] == expected(r,x));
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
    /* Repair the last source row of a strip, including the neighbour blend. */
    for (unsigned x = 0; x < 640; x++) argb[15*640+x] ^= 0x00ffffffu;
    g2v_scale_3x_nv12_rows(y[0], uv[0], 2048, 2048, argb, 15, 16);
    for (int r = 39; r <= 51; r++)
        for (int x = 0; x < 1920; x++) assert(y[r][x] == expected(r,x));
    puts("NV12 triangle luma, chroma, stride, band edges and repair passed");
}
