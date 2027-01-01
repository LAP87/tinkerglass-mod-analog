/* Four independent rows in the SIMD lanes for the AArch64 NEON + worker path.
 * CVBS_PQ_SHARP: half-period luma comb, raw subcarrier demodulation, NTSC line
 * comb, 17-tap symmetric boxcar chroma LPF, neutral-only full-band luma detail
 * recovery, luma coring, 7-tap equaliser, dark flat-field hatch filter and
 * plateau de-ringing clamp.  CVBS_PQ_AUTO / CVBS_PQ_RESCUE keep the zero-phase
 * forward/backward chroma LPF, edge-aware vertical chroma blend, detail
 * recovery, adaptive Gaussian luma LPF and edge-preserving vertical denoise.
 * Two pixel workers split a batch's width with a halo on CPU1/CPU3.
 * Clean-room MIT implementation. */
#include <arm_neon.h>

enum { CVBS_BATCH_MAX = 1024 };

typedef struct {
    fm_cvbs_demod_t *grid;
    unsigned count;
    int pq_mode;
    int pq_level;
    float pq_snr_db;
    uint32_t *dst[4];
    float blank[4], scale[4], bc[4], bs[4], gain[4], flip[4];
    uint8_t use_chroma[4];
    int row_y[4];
    int parity[4];
    uint32_t field_id[4];
    int parallel;
    unsigned rem __attribute__((aligned(64)));
    float samples[4][CVBS_BATCH_MAX];
} cvbs_batch;

static inline float32x4_t sample4(const float32x4_t *s, int i, float t)
{
    return vfmaq_n_f32(s[i], s[i + 1] - s[i], t);
}

static inline uint32x4_t byte4(float32x4_t v)
{
    return vminq_u32(vcvtq_u32_f32(vmaxq_f32(v, vdupq_n_f32(0.0f)) * 255.0f + 0.5f),
                     vdupq_n_u32(255));
}

#define CVBS_SPLIT_X 320
#define CVBS_HALO_X  40

/* Per-worker scratch context (two pixel workers process left/right halves). */
typedef struct {
    float32x4_t s[CVBS_BATCH_MAX];
    float32x4_t yv[CVBS_OUT_W];
    float32x4_t ytmp[CVBS_OUT_W];
    float32x4_t csig[CVBS_OUT_W];
    float32x4_t ru[CVBS_OUT_W];
    float32x4_t rv[CVBS_OUT_W];
    float32x4_t ua[CVBS_OUT_W];
    float32x4_t va[CVBS_OUT_W];
    float32x4_t cs[CVBS_OUT_W];
    uint32x4_t  rgba[CVBS_OUT_W];
    float    prev_u[CVBS_OUT_W], prev_v[CVBS_OUT_W];
    int      prev_c_row;
    uint32_t prev_c_field;
    float    prev_y[CVBS_OUT_W];
    int      prev_y_row;
    uint32_t prev_y_field;
    unsigned reset_gen;
} nb_ctx;

static nb_ctx g_nb_ctx[2];
static unsigned g_nb_reset_gen;
static unsigned g_nb_worker_count = 1;
static int g_nb_ctx_inited;

static void nb_ctx_init_all(void)
{
    if (g_nb_ctx_inited) return;
    for (int k = 0; k < 2; ++k) {
        g_nb_ctx[k].prev_c_row = -9;
        g_nb_ctx[k].prev_c_field = 0;
        g_nb_ctx[k].prev_y_row = -9;
        g_nb_ctx[k].prev_y_field = 0;
        g_nb_ctx[k].reset_gen = 0;
    }
    g_nb_reset_gen = 0;
    g_nb_ctx_inited = 1;
}

static void neon_reset_vert_hist(void)
{
    __atomic_add_fetch(&g_nb_reset_gen, 1u, __ATOMIC_RELEASE);
}

static __attribute__((noinline)) void pixel_batch(const cvbs_batch *job, nb_ctx *C,
                                                  int x0, int x1, int wx0, int wx1)
{
    if (C->reset_gen != __atomic_load_n(&g_nb_reset_gen, __ATOMIC_ACQUIRE)) {
        C->prev_c_row = -9; C->prev_c_field = 0;
        C->prev_y_row = -9; C->prev_y_field = 0;
        C->reset_gen = g_nb_reset_gen;
    }
    fm_cvbs_demod_t *d = job->grid;
    const unsigned cnt = job->count;
    const int pq_mode = job->pq_mode;
    const int pq_level = job->pq_level;
    const int sharp = (pq_mode == (int)CVBS_PQ_SHARP);
    const int rescue = (pq_mode == (int)CVBS_PQ_RESCUE);

    /* Transpose only the source samples this worker's pixel range reads. */
    int smin = d->px_ip[x0];
    if (smin < 0) smin = 0;
    int smax = d->px_in[x1 - 1] + 2;
    if (smax > d->px_min_len) smax = d->px_min_len;
    smin &= ~3;
    smax = (smax + 3) & ~3;
    if (smax > CVBS_BATCH_MAX) smax = CVBS_BATCH_MAX;
    for (int i = smin; i < smax; i += 4) {
        float32x4x4_t r;
        for (int k = 0; k < 4; ++k)
            r.val[k] = vld1q_f32(job->samples[k] + i);
        vst4q_f32((float *)(C->s + i), r);
    }

    const float32x4_t blank = vld1q_f32(job->blank);
    const float32x4_t scale = vld1q_f32(job->scale);
    const float32x4_t bc = vld1q_f32(job->bc);
    const float32x4_t bs = vld1q_f32(job->bs);
    const float32x4_t gain = vld1q_f32(job->gain);
    const float32x4_t flip = vld1q_f32(job->flip);
    const float32x4_t zero = vdupq_n_f32(0.0f);

    const float uc_f[4] = {
        job->use_chroma[0] ? 1.0f : 0.0f,
        job->use_chroma[1] ? 1.0f : 0.0f,
        job->use_chroma[2] ? 1.0f : 0.0f,
        job->use_chroma[3] ? 1.0f : 0.0f
    };
    const float32x4_t uc_mask = vld1q_f32(uc_f);
    const float32x4_t eff_gain = gain * uc_mask;

    if (sharp) {
        const int pal = (d->detected_std == CVBS_STD_PAL) ||
                        (d->force_std == CVBS_STD_PAL);
        /* 1. Horizontal half-period comb + raw subcarrier demodulation. */
        for (int x = x0; x < x1; ++x) {
            float32x4_t c = (sample4(C->s, d->px_idx[x], d->px_frac[x]) - blank) * scale;
            float32x4_t a = (sample4(C->s, d->px_ip[x], d->px_fpf[x]) - blank) * scale;
            float32x4_t b = (sample4(C->s, d->px_in[x], d->px_fnf[x]) - blank) * scale;
            float32x4_t y = 0.5f * c + 0.25f * (a + b);
            float32x4_t cs = c - y;
            float32x4_t ru = vfmaq_n_f32(bs * d->lo_sin[x], bc, d->lo_cos[x]);
            float32x4_t rv = vfmaq_n_f32(-bs * d->lo_cos[x], bc, d->lo_sin[x]) * flip;
            float32x4_t chroma = eff_gain * cs;
            C->yv[x] = y;
            C->cs[x] = cs;
            C->csig[x] = chroma * ru;
            C->rv[x] = -(chroma * rv);
        }
        /* 2. NTSC line comb: average raw demodulated chroma with the previous line. */
        {
            int consecutive = cnt == 4;
            for (unsigned k = 1; k < cnt; ++k)
                if (job->row_y[k] != job->row_y[0] + (int)k ||
                    job->field_id[k] != job->field_id[0])
                    consecutive = 0;
            if (consecutive) {
                if (!pal && 1) {
                    const int first_follows =
                        job->row_y[0] == C->prev_c_row + 1 &&
                        job->field_id[0] == C->prev_c_field;
                    float32x4_t mask = vdupq_n_f32(1.0f);
                    if (!first_follows) mask = vsetq_lane_f32(0.0f, mask, 0);
                    for (int x = x0; x < x1; ++x) {
                        float32x4_t cu = C->csig[x], cv = C->rv[x];
                        float32x4_t prev_u = vextq_f32(vdupq_n_f32(C->prev_u[x]), cu, 3);
                        float32x4_t prev_v = vextq_f32(vdupq_n_f32(C->prev_v[x]), cv, 3);
                        C->csig[x] = cu + mask * 0.5f * (prev_u - cu);
                        C->rv[x] = cv + mask * 0.5f * (prev_v - cv);
                        C->prev_u[x] = vgetq_lane_f32(cu, 3);
                        C->prev_v[x] = vgetq_lane_f32(cv, 3);
                    }
                } else {
                    for (int x = x0; x < x1; ++x) {
                        C->prev_u[x] = vgetq_lane_f32(C->csig[x], 3);
                        C->prev_v[x] = vgetq_lane_f32(C->rv[x], 3);
                    }
                }
                C->prev_c_row = job->row_y[3];
                C->prev_c_field = job->field_id[3];
            } else {
                float *ua_f = (float *)C->csig;
                float *va_f = (float *)C->rv;
                for (unsigned k = 0; k < cnt; ++k) {
                    const int follows = (job->row_y[k] == C->prev_c_row + 1 &&
                                         job->field_id[k] == C->prev_c_field);
                    for (int x = x0; x < x1; ++x) {
                        float cu = ua_f[x * 4 + k], cv = va_f[x * 4 + k];
                        if (!pal && 1 && follows) {
                            ua_f[x * 4 + k] = 0.5f * (cu + C->prev_u[x]);
                            va_f[x * 4 + k] = 0.5f * (cv + C->prev_v[x]);
                        }
                        C->prev_u[x] = cu;
                        C->prev_v[x] = cv;
                    }
                    C->prev_c_row = job->row_y[k];
                    C->prev_c_field = job->field_id[k];
                }
            }
        }
        {
            const float32x4_t vone = vdupq_n_f32(1.0f);
            {
                /* 17-tap symmetric boxcar chroma LPF (~0.72 MHz first null), running sum. */
                float32x4_t su = zero, sv = zero;
                for (int k = -8; k <= 8; ++k) {
                    int xi = x0 + k;
                    if (xi < x0) xi = x0;
                    if (xi >= x1) xi = x1 - 1;
                    su += C->csig[xi];
                    sv += C->rv[xi];
                }
                const float inv17 = 1.0f / 17.0f;
                C->ua[x0] = su * inv17;
                C->va[x0] = sv * inv17;
                for (int x = x0 + 1; x < x1; ++x) {
                    int ai = x + 8; if (ai >= x1) ai = x1 - 1;
                    int ri = x - 9; if (ri < x0) ri = x0;
                    su += C->csig[ai] - C->csig[ri];
                    sv += C->rv[ai] - C->rv[ri];
                    C->ua[x] = su * inv17;
                    C->va[x] = sv * inv17;
                }
            }
            if (1) {
                float inv2[4];
                for (unsigned k = 0; k < 4; ++k)
                    inv2[k] = (job->use_chroma[k] && job->gain[k] > 0.25f)
                                  ? (2.0f / job->gain[k]) : 0.0f;
                const float32x4_t inv2_v = vld1q_f32(inv2);
                const float32x4_t dwlo = vdupq_n_f32(0.02f * 0.02f);
                const float32x4_t dwinv = vdupq_n_f32(1.0f / (0.08f * 0.08f - 0.02f * 0.02f));
                for (int x = x0; x < x1; ++x) {
                    float32x4_t u = C->ua[x], v = C->va[x];
                    float32x4_t ru = vfmaq_n_f32(bs * d->lo_sin[x], bc, d->lo_cos[x]);
                    float32x4_t rv = vfmaq_n_f32(-bs * d->lo_cos[x], bc, d->lo_sin[x]) * flip;
                    float32x4_t crem = inv2_v * (u * ru - v * rv);
                    float32x4_t cs = C->cs[x];
                    float32x4_t lo = vminq_f32(cs, zero);
                    float32x4_t hi = vmaxq_f32(cs, zero);
                    float32x4_t delta = vminq_f32(vmaxq_f32(cs - crem, lo), hi);
                    /* Keep full-band luma detail only in neutral areas; saturated
                     * colour areas use the half-period comb luma (no chroma leak). */
                    float32x4_t m2 = vfmaq_f32(u * u, v, v);
                    float32x4_t cw = vmaxq_f32(vminq_f32((m2 - dwlo) * dwinv, vone), zero);
                    cw = cw * cw * (3.0f - 2.0f * cw);
                    C->yv[x] += delta * (vone - cw);
                }
            }
            if (1) {
                const float clo = 6 / 255.0f;
                const float chi = 18 / 255.0f;
                const float cinv_c = 1.0f / (chi - clo);
                const float32x4_t vclo = vdupq_n_f32(clo);
                const float32x4_t vcinv_c = vdupq_n_f32(cinv_c);
                const float c_1_16 = 1.0f / 16.0f, c_4_16 = 4.0f / 16.0f, c_6_16 = 6.0f / 16.0f;
                for (int x = x0; x < x1; ++x) {
                    int xm1 = x > 0 ? x - 1 : 0, xm2 = x > 1 ? x - 2 : 0;
                    int xp1 = x < CVBS_OUT_W - 1 ? x + 1 : CVBS_OUT_W - 1;
                    int xp2 = x < CVBS_OUT_W - 2 ? x + 2 : CVBS_OUT_W - 1;
                    C->ytmp[x] = C->yv[xm2] * c_1_16 + C->yv[xm1] * c_4_16 +
                                   C->yv[x] * c_6_16 + C->yv[xp1] * c_4_16 +
                                   C->yv[xp2] * c_1_16;
                }
                for (int x = x0; x < x1; ++x) {
                    float32x4_t lo = C->ytmp[x];
                    float32x4_t hi = C->yv[x] - lo;
                    float32x4_t a = vabsq_f32(hi);
                    float32x4_t w = vmaxq_f32(vminq_f32((a - vclo) * vcinv_c, vone), zero);
                    w = w * w * (3.0f - 2.0f * w);
                    C->yv[x] = lo + hi * w;
                }
            }
                        {
                for (int x = x0; x < x1; ++x) {
                int xm1 = x > 0 ? x - 1 : 0, xp1 = x < CVBS_OUT_W - 1 ? x + 1 : CVBS_OUT_W - 1;
                int xm2 = x > 1 ? x - 2 : 0, xp2 = x < CVBS_OUT_W - 2 ? x + 2 : CVBS_OUT_W - 1;
                int xm3 = x > 2 ? x - 3 : 0, xp3 = x < CVBS_OUT_W - 3 ? x + 3 : CVBS_OUT_W - 1;
                    float32x4_t acc = C->yv[x] * 1.286600f;
                acc = vfmaq_n_f32(acc, C->yv[xm1] + C->yv[xp1], -0.124050f);
                acc = vfmaq_n_f32(acc, C->yv[xm2] + C->yv[xp2], -0.046590f);
                acc = vfmaq_n_f32(acc, C->yv[xm3] + C->yv[xp3], 0.027340f);
                    C->ytmp[x] = acc;
                }
                for (int x = x0; x < x1; ++x) C->yv[x] = C->ytmp[x];
            }

            {
                /* 17-tap dark flat-field luma boxcar: suppresses the source
                 * dither / ~2.25 MHz hatch while preserving edges. */
                float32x4_t *mean = (float32x4_t *)(void *)C->rgba;
                const float inv17 = 1.0f / 17.0f;
                float32x4_t sum = zero;
                for (int k = -8; k <= 8; ++k) {
                    int xi = x0 + k;
                    if (xi < x0) xi = x0;
                    if (xi >= x1) xi = x1 - 1;
                    sum += C->yv[xi];
                }
                C->cs[x0] = C->yv[x0];
                mean[x0] = sum * inv17;
                for (int x = x0 + 1; x < x1; ++x) {
                    int ai = x + 8; if (ai >= x1) ai = x1 - 1;
                    int ri = x - 9; if (ri < x0) ri = x0;
                    sum += C->yv[ai] - C->yv[ri];
                    C->cs[x] = C->yv[x];
                    mean[x] = sum * inv17;
                }
                const float32x4_t vcut = vdupq_n_f32(125.0f / 255.0f);
                const float32x4_t vsoftd = vdupq_n_f32(255.0f / 8.0f);
                const float32x4_t vemax = vdupq_n_f32(28.0f / 255.0f);
                const float32x4_t vesoft = vdupq_n_f32(255.0f / 8.0f);
                for (int x = x0; x < x1; ++x) {
                    float32x4_t m = mean[x];
                    if (vmaxvq_u32(vcltq_f32(m, vcut)) == 0u) {
                        C->yv[x] = C->cs[x];
                        continue;
                    }
                    const int xm9 = x > 9 ? x - 9 : 0, xm8 = x > 8 ? x - 8 : 0;
                    const int xp8 = x < CVBS_OUT_W - 8 ? x + 8 : CVBS_OUT_W - 1;
                    const int xp9 = x < CVBS_OUT_W - 9 ? x + 9 : CVBS_OUT_W - 1;
                    float32x4_t wd = vmaxq_f32(vminq_f32((vcut - m) * vsoftd, vone), zero);
                    wd = wd * wd * (3.0f - 2.0f * wd);
                    float32x4_t l = (C->cs[xm9] + C->cs[xm8]) * 0.5f;
                    float32x4_t r = (C->cs[xp8] + C->cs[xp9]) * 0.5f;
                    float32x4_t we = vmaxq_f32(vminq_f32((vemax - vabsq_f32(l - r)) * vesoft, vone), zero);
                    we = we * we * (3.0f - 2.0f * we);
                    float32x4_t w = wd * we;
                    float32x4_t y = C->cs[x];
                    C->yv[x] = y + w * (m - y);
                }
            }
            if (1) {
                const float inv3 = 1.0f / 3.0f;
                const float32x4_t vside = vdupq_n_f32(12 / 255.0f);
                const float32x4_t vflat = vdupq_n_f32(45 / 255.0f);
                const float32x4_t vemax = vdupq_n_f32(250 / 255.0f);
                const int clx0 = wx0 > 16 ? wx0 : 16;
                const int clx1 = wx1 < CVBS_OUT_W - 16 ? wx1 : CVBS_OUT_W - 16;
                for (int x = x0; x < x1; ++x) C->ytmp[x] = C->yv[x];
                for (int x = clx0; x < clx1; x += 4) {
                    const int xc = x + 2;
                    const float32x4_t l0 = C->yv[xc - 7];
                    const float32x4_t l1 = C->yv[xc - 11];
                    const float32x4_t l2 = C->yv[xc - 16];
                    const float32x4_t r0 = C->yv[xc + 7];
                    const float32x4_t r1 = C->yv[xc + 11];
                    const float32x4_t r2 = C->yv[xc + 16];
                    const float32x4_t L = (l0 + l1 + l2) * inv3;
                    const float32x4_t R = (r0 + r1 + r2) * inv3;
                    const float32x4_t lmax = vmaxq_f32(vmaxq_f32(l0, l1), l2);
                    const float32x4_t lmin = vminq_f32(vminq_f32(l0, l1), l2);
                    const float32x4_t rmax = vmaxq_f32(vmaxq_f32(r0, r1), r2);
                    const float32x4_t rmin = vminq_f32(vminq_f32(r0, r1), r2);
                    const float32x4_t lo = vminq_f32(L, R);
                    const float32x4_t hi = vmaxq_f32(L, R);
                    uint32x4_t gate = vcgtq_f32(vsubq_f32(hi, lo), vside);
                    gate = vandq_u32(gate, vcltq_f32(vsubq_f32(lmax, lmin), vflat));
                    gate = vandq_u32(gate, vcltq_f32(vsubq_f32(rmax, rmin), vflat));
                    if (vmaxvq_u32(gate) != 0u) {
                        for (int k = 0; k < 4; ++k) {
                            float32x4_t y = C->yv[x + k];
                            float32x4_t ex = vmaxq_f32(vsubq_f32(y, hi), vsubq_f32(lo, y));
                            uint32x4_t mask = vandq_u32(gate, vcleq_f32(ex, vemax));
                            float32x4_t cl = vminq_f32(vmaxq_f32(y, lo), hi);
                            C->ytmp[x + k] = vbslq_f32(mask, cl, y);
                        }
                    }
                }
                for (int x = wx0; x < wx1; ++x) C->yv[x] = C->ytmp[x];
            }
            const float lo2 = 0.025f * 0.025f, hi2 = 0.140f * 0.140f;
            const float cinv = 1.0f / (hi2 - lo2);
            const float32x4_t vlo2 = vdupq_n_f32(lo2), vcinv = vdupq_n_f32(cinv);
            for (int x = wx1 - 2; x >= wx0; x -= 2) {
                float32x4_t u0 = C->ua[x], v0 = C->va[x];
                float32x4_t u1 = C->ua[x + 1], v1 = C->va[x + 1];
                if (1) {
                    float32x4_t m0 = vfmaq_f32(u0 * u0, v0, v0);
                    float32x4_t m1 = vfmaq_f32(u1 * u1, v1, v1);
                    float32x4_t sc = vmaxq_f32(vminq_f32((vmaxq_f32(m0, m1) - vlo2) * vcinv, vone), zero);
                    sc = sc * sc * (3.0f - 2.0f * sc);
                    u0 *= sc; v0 *= sc; u1 *= sc; v1 *= sc;
                }
                float32x4_t y0 = C->yv[x], y1 = C->yv[x + 1];
                float32x4_t r0f = vfmaq_n_f32(y0, v0, 1.140f);
                float32x4_t g0f = vfmsq_n_f32(vfmsq_n_f32(y0, u0, 0.395f), v0, 0.581f);
                float32x4_t b0f = vfmaq_n_f32(y0, u0, 2.032f);
                float32x4_t r1f = vfmaq_n_f32(y1, v1, 1.140f);
                float32x4_t g1f = vfmsq_n_f32(vfmsq_n_f32(y1, u1, 0.395f), v1, 0.581f);
                float32x4_t b1f = vfmaq_n_f32(y1, u1, 2.032f);
                uint32x4_t red   = byte4(r0f);
                uint32x4_t green = byte4(g0f);
                uint32x4_t blue  = byte4(b0f);
                C->rgba[x] = vdupq_n_u32(0xff000000u) | (red << 16) | (green << 8) | blue;
                red   = byte4(r1f);
                green = byte4(g1f);
                blue  = byte4(b1f);
                C->rgba[x + 1] = vdupq_n_u32(0xff000000u) | (red << 16) | (green << 8) | blue;
            }
        }
        for (int x = wx0; x < wx1; x += 4) {
            uint32x4x4_t out = vld4q_u32((const uint32_t *)(C->rgba + x));
            for (unsigned k = 0; k < cnt; ++k)
                vst1q_u32(job->dst[k] + x, out.val[k]);
        }
        return;
    }

    const int any_chroma = (!rescue) && (job->use_chroma[0] || job->use_chroma[1] ||
                                         job->use_chroma[2] || job->use_chroma[3]);
    const float detail_keep = (pq_level < 128) ? (1.0f - (float)pq_level * (1.0f / 128.0f)) : 0.0f;

    /* 1. Comb separation + raw subcarrier demodulation across 4 rows in parallel. */
    for (int x = 0; x < CVBS_OUT_W; ++x) {
        float32x4_t c = (sample4(C->s, d->px_idx[x], d->px_frac[x]) - blank) * scale;
        float32x4_t a = (sample4(C->s, d->px_ip[x], d->px_fpf[x]) - blank) * scale;
        float32x4_t b = (sample4(C->s, d->px_in[x], d->px_fnf[x]) - blank) * scale;
        float32x4_t y = 0.5f * c + 0.25f * (a + b);
        float32x4_t cs = c - y;
        C->yv[x] = y;
        C->csig[x] = cs;
        if (any_chroma) {
            float32x4_t ru = vfmaq_n_f32(bs * d->lo_sin[x], bc, d->lo_cos[x]);
            float32x4_t rv = vfmaq_n_f32(-bs * d->lo_cos[x], bc, d->lo_sin[x]) * flip;
            C->ru[x] = ru;
            C->rv[x] = rv;
            float32x4_t ch = eff_gain * cs;
            C->ua[x] = ch * ru;
            C->va[x] = -(ch * rv);
        } else {
            C->ua[x] = zero;
            C->va[x] = zero;
        }
    }

    if (any_chroma) {
        /* 2. Zero-phase forward + backward chroma LPF (no rightward color shift). */
        const float alpha = (pq_level >= 128) ? 0.38f : 0.32f;
        float32x4_t uf = C->ua[0], vf = C->va[0];
        for (int x = 0; x < CVBS_OUT_W; ++x) {
            uf = vfmaq_n_f32(uf, C->ua[x] - uf, alpha);
            vf = vfmaq_n_f32(vf, C->va[x] - vf, alpha);
            C->ua[x] = uf;
            C->va[x] = vf;
        }
        uf = C->ua[CVBS_OUT_W - 1];
        vf = C->va[CVBS_OUT_W - 1];
        for (int x = CVBS_OUT_W - 1; x >= 0; --x) {
            uf = vfmaq_n_f32(uf, C->ua[x] - uf, alpha);
            vf = vfmaq_n_f32(vf, C->va[x] - vf, alpha);
            C->ua[x] = uf;
            C->va[x] = vf;
        }

        /* 3. Edge-aware vertical chroma blend (sequential over the 4 rows). */
        float *ua_f = (float *)C->ua;
        float *va_f = (float *)C->va;
        for (unsigned k = 0; k < cnt; ++k) {
            if (!job->use_chroma[k]) continue;
            const int follows = (job->row_y[k] == C->prev_c_row + 1 &&
                                 job->field_id[k] == C->prev_c_field);
            if (follows) {
                if (pq_level < 128) {
                    const float lim = 0.12f * job->gain[k];
                    for (int x = 0; x < CVBS_OUT_W; ++x) {
                        float u = ua_f[x * 4 + k], v = va_f[x * 4 + k];
                        float du = C->prev_u[x] - u, dv = C->prev_v[x] - v;
                        float ad = (du < 0.0f ? -du : du) + (dv < 0.0f ? -dv : dv);
                        if (ad < lim) {
                            u += 0.25f * du;
                            v += 0.25f * dv;
                            ua_f[x * 4 + k] = u;
                            va_f[x * 4 + k] = v;
                        }
                    }
                } else {
                    const float keep = 0.78f * ((float)pq_level * (1.0f / 256.0f));
                    const float lim = 0.60f * job->gain[k];
                    for (int x = 0; x < CVBS_OUT_W; ++x) {
                        float u = ua_f[x * 4 + k], v = va_f[x * 4 + k];
                        float du = C->prev_u[x] - u, dv = C->prev_v[x] - v;
                        float ad = (du < 0.0f ? -du : du) + (dv < 0.0f ? -dv : dv);
                        if (ad < lim) {
                            u += keep * du;
                            v += keep * dv;
                            ua_f[x * 4 + k] = u;
                            va_f[x * 4 + k] = v;
                        }
                    }
                }
            }
            for (int x = 0; x < CVBS_OUT_W; ++x) {
                C->prev_u[x] = ua_f[x * 4 + k];
                C->prev_v[x] = va_f[x * 4 + k];
            }
            C->prev_c_row = job->row_y[k];
            C->prev_c_field = job->field_id[k];
        }

        /* 4. Luma detail recovery: subtract remodulated filtered chroma from c_sig. */
        if (detail_keep > 0.0f) {
            float inv2[4];
            for (unsigned k = 0; k < 4; ++k) {
                inv2[k] = (job->use_chroma[k] && job->gain[k] > 0.25f)
                              ? (2.0f / job->gain[k]) : 0.0f;
            }
            const float32x4_t inv2_v = vld1q_f32(inv2);
            for (int x = 0; x < CVBS_OUT_W; ++x) {
                float32x4_t cs = C->csig[x];
                float32x4_t crem = inv2_v * (C->ua[x] * C->ru[x] - C->va[x] * C->rv[x]);
                float32x4_t lo = vminq_f32(cs, zero);
                float32x4_t hi = vmaxq_f32(cs, zero);
                float32x4_t delta = vminq_f32(vmaxq_f32(cs - crem, lo), hi);
                C->yv[x] = vfmaq_n_f32(C->yv[x], delta, detail_keep);
            }
        }
    } else if (detail_keep > 0.0f && d->sample_rate_hz >= 10000000u) {
        /* Mono / no color subcarrier (>=10 MSPS): restore full composite sharpness when clean. */
        for (int x = 0; x < CVBS_OUT_W; ++x) {
            C->yv[x] = vfmaq_n_f32(C->yv[x], C->csig[x], detail_keep);
        }
    }

    /* 5. Adaptive 7-tap Gaussian horizontal luma LPF (skipped when clean / k == 0). */
    const int k_lpf = (pq_level * 8 + 128) / 256;
    if (k_lpf > 0) {
        const float t0 = d->pq_lpf_taps[k_lpf][0];
        const float t1 = d->pq_lpf_taps[k_lpf][1];
        const float t2 = d->pq_lpf_taps[k_lpf][2];
        const float t3 = d->pq_lpf_taps[k_lpf][3];
        for (int x = 0; x < CVBS_OUT_W; ++x) {
            int xm1 = x > 0 ? x - 1 : 0;
            int xm2 = x > 1 ? x - 2 : 0;
            int xm3 = x > 2 ? x - 3 : 0;
            int xp1 = x < CVBS_OUT_W - 1 ? x + 1 : CVBS_OUT_W - 1;
            int xp2 = x < CVBS_OUT_W - 2 ? x + 2 : CVBS_OUT_W - 1;
            int xp3 = x < CVBS_OUT_W - 3 ? x + 3 : CVBS_OUT_W - 1;
            float32x4_t acc = C->yv[x] * t0;
            acc = vfmaq_n_f32(acc, C->yv[xm1] + C->yv[xp1], t1);
            acc = vfmaq_n_f32(acc, C->yv[xm2] + C->yv[xp2], t2);
            acc = vfmaq_n_f32(acc, C->yv[xm3] + C->yv[xp3], t3);
            C->ytmp[x] = acc;
        }
        for (int x = 0; x < CVBS_OUT_W; ++x) C->yv[x] = C->ytmp[x];
    }

    /* 6. Edge-preserving vertical luma denoise when noisy (AUTO level >= 128 or RESCUE). */
    if (rescue || pq_level >= 128) {
        float t_codes = 4.0f + (26.0f - job->pq_snr_db) * 1.2f;
        if (t_codes < 4.0f) t_codes = 4.0f;
        if (t_codes > 24.0f) t_codes = 24.0f;
        const float T = t_codes * (1.0f / 255.0f);
        const float twoT = 2.0f * T;
        float *yv_f = (float *)C->yv;
        for (unsigned k = 0; k < cnt; ++k) {
            const int follows = (job->row_y[k] == C->prev_y_row + 1 &&
                                 job->field_id[k] == C->prev_y_field);
            if (follows) {
                for (int x = 0; x < CVBS_OUT_W; ++x) {
                    float yv = yv_f[x * 4 + k];
                    float diff = C->prev_y[x] - yv;
                    float ad = diff < 0.0f ? -diff : diff;
                    float w = (ad < T) ? ad : (twoT - ad);
                    if (w > 0.0f) yv += (diff < 0.0f ? -0.5f * w : 0.5f * w);
                    yv_f[x * 4 + k] = yv;
                }
            }
            for (int x = 0; x < CVBS_OUT_W; ++x) C->prev_y[x] = yv_f[x * 4 + k];
            C->prev_y_row = job->row_y[k];
            C->prev_y_field = job->field_id[k];
        }
    } else {
        C->prev_y_row = -9;
    }

    /* 7. Rec.601 YUV -> ARGB8888 and transpose out to the 4 destination rows. */
    for (int x = 0; x < CVBS_OUT_W; ++x) {
        float32x4_t y = C->yv[x];
        if (any_chroma) {
            float32x4_t u = C->ua[x], v = C->va[x];
            uint32x4_t red   = byte4(vfmaq_n_f32(y, v, 1.140f));
            uint32x4_t green = byte4(vfmsq_n_f32(vfmsq_n_f32(y, u, 0.395f), v, 0.581f));
            uint32x4_t blue  = byte4(vfmaq_n_f32(y, u, 2.032f));
            C->rgba[x] = vdupq_n_u32(0xff000000u) | (red << 16) | (green << 8) | blue;
        } else {
            uint32x4_t g8 = byte4(y);
            C->rgba[x] = vdupq_n_u32(0xff000000u) | (g8 << 16) | (g8 << 8) | g8;
        }
    }
    for (int x = 0; x < CVBS_OUT_W; x += 4) {
        uint32x4x4_t out = vld4q_u32((const uint32_t *)(C->rgba + x));
        for (unsigned k = 0; k < cnt; ++k)
            vst1q_u32(job->dst[k] + x, out.val[k]);
    }
}

#define CVBS_BATCH_SLOTS 4u
static cvbs_batch batches[CVBS_BATCH_SLOTS];
static unsigned prod_idx;
static int batching;

static inline void mark_batch_rows_done(const cvbs_batch *job)
{
    for (unsigned k = 0; k < job->count; ++k) {
        int y = job->row_y[k];
        if (y >= 0 && y < CVBS_OUT_H_MAX)
            __atomic_store_n(&job->grid->row_done_id[y], job->field_id[k],
                             __ATOMIC_RELEASE);
    }
    void (*rh)(void *, fm_cvbs_demod_t *, int) = job->grid->row_hook;
    if (rh) {
        for (unsigned k = 0; k < job->count; ++k)
            rh(job->grid->row_hook_ctx, job->grid, job->row_y[k]);
    }
}

static void post_batch(cvbs_batch *job)
{
    for (unsigned k = 0; k < job->count; ++k)
        temporal_row_apply(job->grid, job->dst[k], job->row_y[k], job->parity[k]);
    mark_batch_rows_done(job);
}

#ifdef ODJI_CVBS_WORKER
/* One producer (the daemon) and up to two pixel workers splitting a batch's
 * width (left/right with a small halo) on two cores. Each worker owns its
 * scratch context. No worker survives the freestanding daemon's exit_group(). */
static unsigned cons_idx2[2];
static unsigned batch_pending2[2] __attribute__((aligned(64)));
static unsigned char pixel_stack2[2][65536] __attribute__((aligned(16)));
static int worker_enabled;
static int worker_count;

static void batch_futex(unsigned *addr, unsigned op, unsigned val)
{
    register unsigned long x0 __asm__("x0") = (unsigned long)addr;
    register unsigned long x1 __asm__("x1") = op;
    register unsigned long x2 __asm__("x2") = val;
    register unsigned long x3 __asm__("x3") = 0;
    register unsigned long x8 __asm__("x8") = 98; /* futex */
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
}

static __attribute__((used, noreturn)) void pixel_worker_entry(int id)
{
#if defined(__aarch64__)
    {
        unsigned long mask = (id == 0) ? 2UL : 8UL; /* CPU1 / CPU3 */
        register unsigned long x0 __asm__("x0") = 0;
        register unsigned long x1 __asm__("x1") = 8;
        register unsigned long x2 __asm__("x2") = (unsigned long)&mask;
        register unsigned long x8 __asm__("x8") = 122;
        __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    }
    {
        register long x0 __asm__("x0") = 0;
        register long x1 __asm__("x1") = 0;
        register long x2 __asm__("x2") = -15;
        register long x8 __asm__("x8") = 140;
        __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    }
    {
        struct { int prio; } sp;
        sp.prio = 55;
        register long x0 __asm__("x0") = 0;
        register long x1 __asm__("x1") = 1; /* SCHED_FIFO */
        register long x2 __asm__("x2") = (long)&sp;
        register long x8 __asm__("x8") = 119;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    }
#endif
    nb_ctx *C = &g_nb_ctx[id];
    for (;;) {
        unsigned p = 0;
        for (int i = 0; i < 256 && !p; ++i)
            p = __atomic_load_n(&batch_pending2[id], __ATOMIC_ACQUIRE);
        if (!p) {
            batch_futex(&batch_pending2[id], 128, 0); /* FUTEX_WAIT_PRIVATE */
            continue;
        }
        cvbs_batch *job = &batches[cons_idx2[id]];
        if (!(id == 1 && !job->parallel)) {
            if (job->parallel) {
                const int x0 = (id == 0) ? 0 : (CVBS_SPLIT_X - CVBS_HALO_X);
                const int x1 = (id == 0) ? (CVBS_SPLIT_X + CVBS_HALO_X) : CVBS_OUT_W;
                const int wx0 = (id == 0) ? 0 : CVBS_SPLIT_X;
                const int wx1 = (id == 0) ? CVBS_SPLIT_X : CVBS_OUT_W;
                pixel_batch(job, C, x0, x1, wx0, wx1);
            } else {
                pixel_batch(job, C, 0, CVBS_OUT_W, 0, CVBS_OUT_W);
            }
            if (id == 0 || job->parallel) {
                unsigned prev = __atomic_fetch_sub(&job->rem, 1u, __ATOMIC_ACQ_REL);
                if (prev == 1u) post_batch(job);
            }
        }
        cons_idx2[id] = (cons_idx2[id] + 1u) % CVBS_BATCH_SLOTS;
        __atomic_fetch_sub(&batch_pending2[id], 1u, __ATOMIC_ACQ_REL);
        batch_futex(&batch_pending2[id], 129, 1); /* FUTEX_WAKE_PRIVATE */
    }
}

static __attribute__((used, noreturn)) void pixel_worker0(void) { pixel_worker_entry(0); }
static __attribute__((used, noreturn)) void pixel_worker1(void) { pixel_worker_entry(1); }

/* No libc, TLS or heap. The child enters with a fresh aligned stack. */
static __attribute__((naked)) long spawn_worker0(unsigned long flags, void *top)
{
    __asm__ volatile("mov x8, #220\n"
                     "svc 0\n"
                     "cbz x0, pixel_worker0\n"
                     "ret\n");
}
static __attribute__((naked)) long spawn_worker1(unsigned long flags, void *top)
{
    __asm__ volatile("mov x8, #220\n"
                     "svc 0\n"
                     "cbz x0, pixel_worker1\n"
                     "ret\n");
}

#ifdef ODJI_CVBS_PIN
static int bind_cpu(unsigned long mask)
{
    register unsigned long x0 __asm__("x0") = 0;
    register unsigned long x1 __asm__("x1") = sizeof(mask);
    register unsigned long x2 __asm__("x2") = (unsigned long)&mask;
    register unsigned long x8 __asm__("x8") = 122;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (int)x0;
}
#endif
int cvbs_start_worker(void)
{
    if (worker_enabled) return 1;
    prod_idx = 0U;
    cons_idx2[0] = cons_idx2[1] = 0U;
    batch_pending2[0] = batch_pending2[1] = 0U;
    nb_ctx_init_all();
    worker_count = 0;
    g_nb_worker_count = 1;
#ifdef ODJI_CVBS_PIN
    if (bind_cpu(2)) return 0;
#endif
    if (spawn_worker0(0x50f00, pixel_stack2[0] + sizeof pixel_stack2[0]) > 0) {
        worker_enabled = 1;
        worker_count = 1;
    }
    if (worker_enabled) {
#ifdef ODJI_CVBS_PIN
        if (bind_cpu(8) == 0) {
            if (spawn_worker1(0x50f00, pixel_stack2[1] + sizeof pixel_stack2[1]) > 0) {
                worker_count = 2;
                g_nb_worker_count = 2;
            }
        }
        (void)bind_cpu(1);
#else
        if (spawn_worker1(0x50f00, pixel_stack2[1] + sizeof pixel_stack2[1]) > 0) {
            worker_count = 2;
            g_nb_worker_count = 2;
        }
#endif
    } else {
#ifdef ODJI_CVBS_PIN
        (void)bind_cpu(1);
#endif
    }
    return worker_enabled;
}
#endif

static void submit_batch(void)
{
    cvbs_batch *job = &batches[prod_idx];
    if (!job->count) return;
#ifdef ODJI_CVBS_WORKER
    if (worker_enabled) {
        unsigned nw = (unsigned)g_nb_worker_count;
        job->parallel = (nw == 2u && job->pq_mode == (int)CVBS_PQ_SHARP) ? 1 : 0;
        job->rem = job->parallel ? 2u : 1u;
        __atomic_fetch_add(&batch_pending2[0], 1u, __ATOMIC_RELEASE);
        batch_futex(&batch_pending2[0], 129, 1);
        if (nw == 2u) {
            __atomic_fetch_add(&batch_pending2[1], 1u, __ATOMIC_RELEASE);
            batch_futex(&batch_pending2[1], 129, 1);
        }
        unsigned next = (prod_idx + 1u) % CVBS_BATCH_SLOTS;
        for (;;) {
            unsigned p0 = __atomic_load_n(&batch_pending2[0], __ATOMIC_ACQUIRE);
            unsigned p1 = (nw == 2u) ? __atomic_load_n(&batch_pending2[1], __ATOMIC_ACQUIRE) : 0u;
            if (p0 < CVBS_BATCH_SLOTS && p1 < CVBS_BATCH_SLOTS) break;
            if (p0 >= CVBS_BATCH_SLOTS)
                batch_futex(&batch_pending2[0], 128, p0);
            else
                batch_futex(&batch_pending2[1], 128, p1);
        }
        prod_idx = next;
        batches[prod_idx].count = 0;
        return;
    }
#endif
    nb_ctx_init_all();
    pixel_batch(job, &g_nb_ctx[0], 0, CVBS_OUT_W, 0, CVBS_OUT_W);
    post_batch(job);
    job->count = 0;
    prod_idx = (prod_idx + 1u) % CVBS_BATCH_SLOTS;
    batches[prod_idx].count = 0;
}

static void drain_batches(void)
{
    submit_batch();
#ifdef ODJI_CVBS_WORKER
    if (worker_enabled) {
        unsigned nw = (unsigned)g_nb_worker_count;
        for (;;) {
            unsigned p0 = __atomic_load_n(&batch_pending2[0], __ATOMIC_ACQUIRE);
            unsigned p1 = (nw == 2u) ? __atomic_load_n(&batch_pending2[1], __ATOMIC_ACQUIRE) : 0u;
            if (!p0 && !p1) break;
            if (p0)
                batch_futex(&batch_pending2[0], 128, p0);
            else
                batch_futex(&batch_pending2[1], 128, p1);
        }
        /* Workers decrement pending after post_batch; wait until both are idle. */
    }
#endif
}

static void queue_row(fm_cvbs_demod_t *d, uint32_t *dst, float blank,
                      float scale, float bc, float bs, float gain, int flip,
                      int use_chroma, int row_y, uint32_t field_id)
{
    cvbs_batch *job = &batches[prod_idx];
    if (job->count > 0 && (job->pq_mode != (int)d->pq_mode || job->pq_level != d->pq_level)) {
        submit_batch();
        job = &batches[prod_idx];
    }
    unsigned k = job->count++;
    job->grid = d;
    job->pq_mode = (int)d->pq_mode;
    job->pq_level = d->pq_level;
    job->pq_snr_db = d->pq_snr_db;
    job->dst[k] = dst;
    job->blank[k] = blank;
    job->scale[k] = scale;
    job->bc[k] = bc;
    job->bs[k] = bs;
    job->gain[k] = gain;
    job->flip[k] = flip ? -1.0f : 1.0f;
    job->use_chroma[k] = (uint8_t)(use_chroma ? 1 : 0);
    job->row_y[k] = row_y;
    job->parity[k] = d->field_parity & 1;
    job->field_id[k] = field_id;
    for (int i = 0; i < d->px_min_len; ++i) job->samples[k][i] = d->line_buf[i];
    if (job->count == 4) submit_batch();
}
