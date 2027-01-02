/* Exercise the daemon's AArch64 kernels without a Linux pixel thread. */
#include <stdio.h>
#include <math.h>
#include <assert.h>
#define ODJI_CVBS_NEON 1
#include "../view/g2/fm_cvbs_demod.c"

static fm_cvbs_demod_t d;
static int callbacks, missing, old_format;
static void finished(void *ctx, fm_cvbs_demod_t *grid, int y)
{
    (void)ctx;
    callbacks++;
    missing += !grid->row_written[y] || !grid->row_queued[y] ||
               grid->row_done_id[y] != grid->frames_completed;
    old_format += grid->detected_std == CVBS_STD_NTSC;
}
static void setup(void)
{
    fm_cvbs_init(&d, 15360000, 1);
    fm_cvbs_set_std(&d, CVBS_STD_NTSC);
    fm_cvbs_set_pq_mode(&d, CVBS_PQ_SHARP);
    fm_cvbs_set_row_hook(&d, finished, NULL);
    callbacks = missing = old_format = 0;
    assert(d.px_min_len <= CVBS_BATCH_MAX);
    for (int x = 0; x < d.px_min_len; x++)
        d.line_buf[x] = 0.5f + 0.22f * sinf(x * 6.2831853f * 3.579545f / 15.36f);
}
static void row(int y, int color)
{
    queue_row(&d, &d.fb[y * CVBS_OUT_W], 0, 1, 1, 0, 4, 0, color, y, d.frames_completed);
}
static int colored(int y)
{
    int n = 0;
    for (int x = 0; x < CVBS_OUT_W; x++) {
        uint32_t c = d.fb[y * CVBS_OUT_W + x];
        n += (c & 255) != ((c >> 8) & 255) || (c & 255) != ((c >> 16) & 255);
    }
    return n;
}
int main(void)
{
    int failures = 0;
    for (int n = 1; n <= 4; ++n) {
        setup();
        for (int i = 0; i < n; ++i) row(i, i != 1);
        fm_cvbs_flush_fb(&d);
        printf("batch %d callbacks %d missing %d color %d leakage %d\n",
               n, callbacks, missing, colored(0), n > 1 ? colored(1) : 0);
        failures += callbacks != n || missing || !colored(0) || (n > 1 && colored(1));
    }
    setup();
    for (int i = 0; i < 4; ++i) row(i, 1);
    row(4, 0);
    fm_cvbs_flush_fb(&d);
    failures += colored(4) != 0;
    for (int mode = 0; mode < 3; ++mode) {
        setup();
        d.seq_valid = 1;
        row(1, 1);
        if (mode == 0) fm_cvbs_set_std(&d, CVBS_STD_PAL);
        if (mode == 1) fm_cvbs_reset_line(&d);
        if (mode == 2) fm_cvbs_set_pq_mode(&d, CVBS_PQ_AUTO);
        printf("transition %d drained %d old format %d\n", mode, callbacks, old_format);
        failures += callbacks != 1 || old_format != 1;
        if (mode < 2) failures += d.row_written[1] != 0;
        fm_cvbs_flush_fb(&d);
        failures += callbacks != 1;
    }
    setup();
    for (int i = 0; i < 3; ++i) row(i, 1);
    d.gap_sus_decoding = 1;
    row(3, 1);
    failures += callbacks != 4 || missing != 1 || d.row_written[3] || !d.gap_sus_written[0];
    return failures != 0;
}
