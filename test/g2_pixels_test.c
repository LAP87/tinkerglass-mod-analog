/* Exercise the daemon's AArch64 kernels without a Linux pixel thread. */
#include <stdio.h>
#include <stdlib.h>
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
/* Run both production pixel ranges, alternating execution order. */
static int compare_split(void)
{
    static cvbs_batch job;
    static nb_ctx ctx[3];
    static uint32_t mono[CVBS_BATCH_ROWS][CVBS_OUT_W];
    static uint32_t split[CVBS_BATCH_ROWS][CVBS_OUT_W];
    int mismatch = 0, worst = 0, seam = 0;
    uint32_t seed = 89;
    for (int field = 0; field < 48; ++field) {
        setup();
        fm_cvbs_set_std(&d, field & 1 ? CVBS_STD_PAL : CVBS_STD_NTSC);
        job.grid = &d;
        job.pq_mode = CVBS_PQ_SHARP;
        for (unsigned n = 1; n <= CVBS_BATCH_ROWS; ++n) {
            job.count = n;
            for (unsigned i = 0; i < n; ++i) {
                job.dst[i] = mono[i];
                job.row_y[i] = (int)(n*(n-1)/2+i);
                job.field_id[i] = field;
                job.blank[i] = 0;
                job.scale[i] = 1;
                job.bc[i] = job.bs[i] = .7071f;
                job.gain[i] = 2;
                job.flip[i] = i & field & 1 ? -1 : 1;
                job.use_chroma[i] = i % 3 != 2;
                for (int x = 0; x < d.px_min_len; ++x) {
                    seed = seed*1664525u+1013904223u;
                    job.samples[i][x] = (seed >> 24) / 255.f;
                }
            }
            for (int off = 0; off < (int)n; off += 4) {
                int cnt = (int)n-off > 4 ? 4 : (int)n-off;
                pixel_batch(&job,&ctx[0],0,CVBS_OUT_W,0,CVBS_OUT_W,off,cnt);
            }
            for (unsigned i = 0; i < n; i++) job.dst[i] = split[i];
            for (int k = 0; k < 2; ++k) {
                int right = (field + n + k) & 1;
                for (int off = 0; off < (int)n; off += 4) {
                    int cnt = (int)n-off > 4 ? 4 : (int)n-off;
                    pixel_batch(&job,&ctx[1+right],right ? CVBS_SPLIT_X-CVBS_HALO_X : 0,
                                right ? CVBS_OUT_W : CVBS_SPLIT_X+CVBS_HALO_X,
                                right ? CVBS_SPLIT_X : 0,right ? CVBS_OUT_W : CVBS_SPLIT_X,off,cnt);
                }
            }
            for (unsigned i = 0; i < n; ++i) for (int x = 0; x < CVBS_OUT_W; ++x) {
                if ((split[i][x] >> 24) != 255) return 1;
                if (mono[i][x] == split[i][x]) continue;
                mismatch++;
                if (abs(x-CVBS_SPLIT_X) <= 12) seam++;
                for(int b=0;b<24;b+=8) {
                    int diff=abs((int)((mono[i][x]>>b)&255)-(int)((split[i][x]>>b)&255));
                    if(diff>worst)worst=diff;
                }
            }
        }
    }
    printf("split differences %d seam %d worst %d\n",mismatch,seam,worst);
    /* Different floating-point reduction orders can round one code apart. */
    return worst > 1;
}

int main(void)
{
    int failures = compare_split();
    for (int n = 1; n <= CVBS_BATCH_ROWS; ++n) {
        setup();
        for (int i = 0; i < n; ++i) row(i, i != 1);
        fm_cvbs_flush_fb(&d);
        printf("batch %d callbacks %d missing %d color %d leakage %d\n",
               n, callbacks, missing, colored(0), n > 1 ? colored(1) : 0);
        failures += callbacks != 1 || missing || !colored(0) || (n > 1 && colored(1));
    }
    setup();
    for (int i = 0; i < 4; ++i) row(i, 1);
    row(4, 0);
    fm_cvbs_flush_fb(&d);
    failures += colored(4) != 0;
    for (int y = 0; y < 5; y++)
        failures += !d.row_queued[y] || !d.row_written[y] || d.row_done_id[y] != d.frames_completed;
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
    for (int i = 0; i < CVBS_BATCH_ROWS - 1; ++i) row(i, 1);
    d.gap_sus_decoding = 1;
    row(CVBS_BATCH_ROWS - 1, 1);
    failures += callbacks != 1 || missing != 1 ||
                d.row_written[CVBS_BATCH_ROWS - 1] || !d.gap_sus_written[0];
    return failures != 0;
}
