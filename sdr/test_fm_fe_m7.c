/*
 * test_fm_fe_m7.c — host test for the M7 fixed-point FM front-end (poc-backlog 1.1).
 *
 * Generates a synthetic NTSC-rate FM signal with a known composite waveform
 * (same mapping as test_fm_cvbs.c: cvbs [0..1] -> deviation (cvbs-0.5)*2*dev),
 * pushes it through fm_fe_m7 in realistic DMA-sized chunks and checks:
 *   1. one qualified sync pulse per line
 *   2. active-video tracking error (MAE) against the generated waveform
 *   3. blanking level lands at 0
 *   4. zero-length call is a no-op
 * and reports wall-clock cost per sample.
 *
 * Build:  gcc -O2 -Wall -Wextra fm_fe_m7.c test_fm_fe_m7.c -o /tmp/t && /tmp/t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "fm_fe_m7.h"

#define FS        15360000u
#define DEV_HZ    4000000u
#define N_LINES   30
#define CHUNK     4096

static const double LINE_HZ = 15734.2657;

static double line_cvbs(double t_us)
{
    /* H-sync 0.0 for 4.7 us, blanking 0.286, active = 2-cycle triangle. */
    if (t_us < 4.7)
        return 0.0;
    if (t_us >= 9.6 && t_us < 62.0) {
        double x = (t_us - 9.6) / (62.0 - 9.6);   /* 0..1 across active */
        double tri = 2.0 * (2.0 * x * 2.0);       /* 2 rising ramps     */
        tri = tri - 2.0 * (double)((int)tri / 2);
        if (tri > 1.0) tri = 2.0 - tri;
        return 0.286 + 0.714 * tri;
    }
    return 0.286;
}

static int16_t *make_signal(uint32_t *out_n, double **truth_out)
{
    double line_s = (double)FS / LINE_HZ;
    uint32_t n = (uint32_t)((double)N_LINES * line_s);
    int16_t *iq = malloc((size_t)n * 2u * sizeof(int16_t));
    double *truth = malloc(sizeof(double) * (size_t)n);
    if (!iq || !truth) return NULL;
    *truth_out = truth;

    double phase = 0.0;
    for (uint32_t s = 0; s < n; s++) {
        double t_line = (double)s / line_s;          /* line index, fractional */
        double t_us = (t_line - (double)(int)t_line) * (1e6 / LINE_HZ);
        double cvbs = line_cvbs(t_us);
        truth[s] = cvbs;

        double f = (cvbs - 0.5) * 2.0 * (double)DEV_HZ;
        phase += 2.0 * 3.14159265358979 * f / (double)FS;
        if (phase >  6.28318530717959) phase -= 6.28318530717959;
        if (phase < -6.28318530717959) phase += 6.28318530717959;
        iq[2u * s]     = (int16_t)(9000.0 * cos(phase));
        iq[2u * s + 1] = (int16_t)(9000.0 * sin(phase));
    }
    *out_n = n;
    return iq;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(void)
{
    uint32_t n = 0;
    double *truth = NULL;
    int16_t *iq = make_signal(&n, &truth);
    if (!iq || !truth) { fprintf(stderr, "alloc failed\n"); return 1; }

    int16_t *cvbs = malloc(sizeof(int16_t) * n);
    uint8_t *sync = malloc(n);
    if (!cvbs || !sync) { fprintf(stderr, "alloc failed\n"); return 1; }

    fm_fe_m7_t fe;
    memset(&fe, 0, sizeof(fe));
    fe.sample_rate_hz = FS;
    fe.dev_hz = DEV_HZ;
    fm_fe_m7_init(&fe);

    /* Feed in DMA-sized chunks like the real pipeline would. */
    double t0 = now_ms();
    for (uint32_t off = 0; off < n; off += CHUNK) {
        uint32_t chunk = (n - off < CHUNK) ? n - off : CHUNK;
        if (fm_fe_m7_run(&fe, iq + 2u * off, chunk, cvbs + off, sync + off) < 0) {
            fprintf(stderr, "FAIL: run error at %u\n", off);
            return 1;
        }
    }
    double ms = now_ms() - t0;

    /* 1. One qualified sync edge per line (>= N-2, <= N+2). */
    int fail = 0;
    if (fe.sync_edges + 2 < N_LINES || fe.sync_edges > N_LINES + 2) {
        printf("FAIL sync edges: %u (expected ~%d)\n", fe.sync_edges, N_LINES);
        fail = 1;
    }

    /* 2. Active-video tracking, excluding 2 us guard bands at transitions.
     * Both sides in composite units [0..1]: Q14 centered -> /16384 + 0.5. */
    double line_s = (double)FS / LINE_HZ;
    double mse = 0.0;
    long n_active = 0;
    for (uint32_t s = 0; s < n; s++) {
        double t_line = (double)s / line_s;
        double t_us = (t_line - (double)(int)t_line) * (1e6 / LINE_HZ);
        if (t_us < 11.6 || t_us >= 60.0) continue;   /* active minus guards */
        double want = truth[s];
        double got = (double)cvbs[s] / 16384.0 + 0.5;
        mse += (got - want) * (got - want);
        n_active++;
    }
    double rmse = (n_active > 0) ? sqrt(mse / (double)n_active) : 1.0;
    if (rmse > 0.03) {   /* 3 % of full scale (LUT quantization floor ~0.4 %) */
        printf("FAIL tracking RMSE: %.5f (%ld samples)\n", rmse, n_active);
        fail = 1;
    }

    /* 3. Blanking level: cvbs 0.286 -> Q14 (0.286-0.5)*16384 = -3502. */
    double blk = 0.0;
    long n_blk = 0;
    for (uint32_t s = (uint32_t)(5 * line_s + 6.0e-6 * FS);
         s < (uint32_t)(5 * line_s + 9.0e-6 * FS); s++) {
        blk += cvbs[s];
        n_blk++;
    }
    blk = (n_blk > 0) ? blk / (double)n_blk : 999.0;
    if (blk < -3902.0 || blk > -3102.0) {
        printf("FAIL blanking level: %.1f (expected ~-3502)\n", blk);
        fail = 1;
    }

    /* 4. Zero-length call is a no-op. */
    if (fm_fe_m7_run(&fe, iq, 0, cvbs, sync) != 0) {
        printf("FAIL zero-length call\n");
        fail = 1;
    }

    printf("fm_fe_m7: lines=%d sync_edges=%u track_rmse=%.5f blanking=%.1f "
           "%.3f ms for %u samples (%.1f ns/sample host)\n",
           N_LINES, fe.sync_edges, rmse, blk, ms, n, 1e6 * ms / (double)n);

    free(iq); free(cvbs); free(sync); free(truth);
    if (fail) return 1;
    printf("fm_fe_m7 host test: ALL PASS\n");
    return 0;
}
