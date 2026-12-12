/*
 * bench_demod.c — stage benchmark for fm_cvbs_demod.
 *
 * Times the three costs that dominate the A55 analog path separately:
 *   - the per-sample baseband pipeline (phase input, the AP8 route),
 *   - the i16 discriminator on top of it (the host16 route),
 *   - one 240-line scanline decode (640 px, colour locked),
 *   - the 640x360 blit.
 *
 * It is a *relative* benchmark (x86 host), not an A55 cycle model.  Run it
 * before/after a change to see which stage moved; run the daemon with
 * ODJI_PROFILE=1 for the real on-device split.
 *
 * Build/run:  ./build.sh bench
 */
#define ODJI_FM_CVBS_TEST 1
#include "fm_cvbs_demod.c"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec * 1e-6;
}

/* Best of N: the host is noisy, and we want the steady-state cost. */
#define REPS 5

int main(void)
{
    const uint32_t FS = 15360000u;
    const uint32_t nsamp = (uint32_t)(200 * (1.0 / 59.94) * FS); /* 200 fields */
    static fm_cvbs_demod_t d;

    /* ---- decode_scanline: one plausible composite line ---- */
    fm_cvbs_init(&d, FS, 1);
    d.detected_std = CVBS_STD_NTSC;
    d.out_h = 240;
    d.line_unplaced = 0;
    d.hsync_locked = 1;
    d.line_len = (int)(63.5555e-6 * FS);
    for (int i = 0; i < d.line_len; i++) {
        float t = (float)i / (float)d.line_len;
        float v;
        if (t < 0.074f)      v = -0.30f;   /* sync tip */
        else if (t < 0.148f) v =  0.00f;   /* back porch */
        else                 v =  0.35f + 0.30f * sinf(6.2831853f * 3.579545e6f * (float)i / (float)FS);
        d.line_buf[i] = v;
    }
    const int NL = 240 * 200;
    double best = 1e9;
    for (int r = 0; r < REPS; r++) {
        double t0 = now_ms();
        for (int k = 0; k < NL; k++) { d.cur_line = 20 + (k % 240); fm_cvbs_decode_line_test(&d); }
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("decode_scanline : %7.2f ms / 240-line field  (%.1f ns/px)\n",
           best / 200.0, best * 1e6 / (200.0 * 240 * 640));

    /* Luma-only path (colour killed / weak signal): the split loop. */
    d.enable_color = 0;
    best = 1e9;
    for (int r = 0; r < REPS; r++) {
        double t0 = now_ms();
        for (int k = 0; k < NL; k++) { d.cur_line = 20 + (k % 240); fm_cvbs_decode_line_test(&d); }
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("decode (luma)   : %7.2f ms / 240-line field  (%.1f ns/px)\n",
           best / 200.0, best * 1e6 / (200.0 * 240 * 640));

    /* ---- baseband only (phase bytes) ---- */
    int8_t *ph = malloc(nsamp);
    for (uint32_t i = 0; i < nsamp; i++) ph[i] = (int8_t)((i * 37u) & 0x7fu) - 64;
    best = 1e9;
    for (int r = 0; r < REPS; r++) {
        fm_cvbs_demod_t b; fm_cvbs_init(&b, FS, 1);
        double t0 = now_ms();
        fm_cvbs_process_phase_i8(&b, ph, nsamp);
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("baseband (ap8)  : %7.2f ms / field  (%.1f ns/sample)\n",
           best / 200.0, best * 1e6 / (double)nsamp);

    /* ---- discriminator + baseband (host16) ---- */
    int16_t *iq = malloc((size_t)nsamp * 4u);
    for (uint32_t i = 0; i < nsamp; i++) {
        iq[2u * i]     = (int16_t)(9000.0f * sinf((float)i * 0.01f));
        iq[2u * i + 1] = (int16_t)(9000.0f * cosf((float)i * 0.01f));
    }
    best = 1e9;
    for (int r = 0; r < REPS; r++) {
        fm_cvbs_demod_t b; fm_cvbs_init(&b, FS, 1);
        double t0 = now_ms();
        fm_cvbs_process_i16(&b, iq, nsamp);
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("i16 (host16)    : %7.2f ms / field  (%.1f ns/sample)\n",
           best / 200.0, best * 1e6 / (double)nsamp);

    /* ---- blit ---- */
    uint32_t *dst = malloc(640u * 360u * 4u);
    best = 1e9;
    for (int r = 0; r < REPS; r++) {
        double t0 = now_ms();
        for (int k = 0; k < 1000; k++) fm_cvbs_blit_640x360(&d, dst, 640);
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("blit 640x360    : %7.3f ms / frame\n", best / 1000.0);

    free(ph); free(iq); free(dst);
    return 0;
}
