/* Host check and microbenchmark: cc -O3 -Wall -Wextra bench_field.c cvbs_field.c -o /tmp/bench_field && /tmp/bench_field */
#define _POSIX_C_SOURCE 200809L
#include "cvbs_int.h"
#include "cvbs_math.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define W CVBS_W
static cvbs_t d;
static uint32_t expected[360 * W], actual[360 * W];

/* Original bilinear scaler (232179e), including the two independent rounding steps. */
static inline uint32_t mix(uint32_t a, uint32_t b, int w8)     /* a + (b - a) * w8 / 256 */
{
    uint32_t r = 0xff000000u;
    for (int sh = 0; sh < 24; sh += 8) {
        int x = (int)((a >> sh) & 255), y = (int)((b >> sh) & 255);
        r |= (uint32_t)((x + (((y - x) * w8) >> 8)) & 255) << sh;
    }
    return r;
}
static void reference(const cvbs_t *d, uint32_t *dst, int aspect_16_9)
{
    const int h = d->rows, p = d->il_score >= 2 ? d->par : 0;
    const int ow = aspect_16_9 ? W : 480, ox = (W - ow) / 2;
    for (int y = 0; y < 360; y++) {
        uint32_t *o = dst + y * W;
        double fy = ((y + 0.5) * (2.0 * h) / 360.0 - 0.5 - p) * 0.5;   /* field row at this frame position */
        int y0 = (int)m_floor(fy), w8 = (int)((fy - y0) * 256.0);
        const uint32_t *A = d->fb + clampi(y0, 0, h - 1) * W, *B = d->fb + clampi(y0 + 1, 0, h - 1) * W;
        for (int x = 0; x < W; x++) {
            if (x < ox || x >= ox + ow) { o[x] = 0xff000000u; continue; }
            double fx = (x - ox + 0.5) * (double)W / ow - 0.5;
            int x0 = clampi((int)fx, 0, W - 2), wx = (int)((fx - x0) * 256.0);
            o[x] = mix(mix(A[x0], A[x0 + 1], wx), mix(B[x0], B[x0 + 1], wx), w8);
        }
    }
}

typedef void (*blit_fn)(const cvbs_t *, uint32_t *, int);

static double measure(blit_fn volatile blit, int wide)
{
    struct timespec start, end;
    const int count = 24;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < count; i++) blit(&d, actual, wide);
    clock_gettime(CLOCK_MONOTONIC, &end);
    return ((end.tv_sec - start.tv_sec) * 1e6 + (end.tv_nsec - start.tv_nsec) * 1e-3) / count;
}

int main(void)
{
    uint32_t seed = 12345;
    int cases = 0;
    d.fb = d.fbuf[0];
    for (int pattern = 0; pattern < 2; pattern++) {
        for (int i = 0; i < W * CVBS_H_MAX; i++) {
            seed = seed * 1664525u + 1013904223u;
            d.fb[i] = pattern ? seed : ((i + i / W) & 1 ? 0xff00ff00u : 0xffff00ffu);
        }
        for (d.rows = 240; d.rows <= 288; d.rows += 48)
            for (d.il_score = 0; d.il_score <= 2; d.il_score += 2)
                for (d.par = 0; d.par <= 1; d.par++)
                    for (int wide = 0; wide <= 1; wide++) {
                        memset(actual, 0, sizeof actual);
                        reference(&d, expected, wide);
                        cvbs_blit_640x360(&d, actual, wide);
                        if (memcmp(expected, actual, sizeof actual)) {
                            fprintf(stderr, "mismatch pattern=%d rows=%d il=%d parity=%d wide=%d\n",
                                    pattern, d.rows, d.il_score, d.par, wide);
                            return 1;
                        }
                        cases++;
                    }
    }
    printf("%d identical 640x360 frames\n", cases);
    d.il_score = 2;
    d.par = 1;
    for (d.rows = 240; d.rows <= 288; d.rows += 48)
        for (int wide = 0; wide <= 1; wide++) {
            double before = measure(reference, wide);
            double after = measure(cvbs_blit_640x360, wide);
            printf("rows=%d %s reference %.1f us, current %.1f us, %.2fx\n",
                   d.rows, wide ? "16:9" : "4:3", before, after, before / after);
        }
    return 0;
}
