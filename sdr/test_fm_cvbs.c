/*
 * test_fm_cvbs.c — Host testbench & synthetic 5.8 GHz FPV VTX I/Q generator
 * for fm_cvbs_demod.{c,h}.
 *
 * Synthesizes realistic NTSC composite baseband (H-sync, V-sync broad pulses,
 * 3.579545 MHz color burst, SMPTE color bars, grayscale ramp, FPV OSD reticle),
 * FM-modulates it to 15.36 MSPS / 7.68 MSPS signed int16 I/Q with intentional
 * +180 kHz LO frequency offset, +/-35% multipath fading, and AWGN noise, then
 * benchmarks our real-time C demodulator and writes a 4-panel visual proof PPM.
 *
 * Environment:
 *   ODJI_DUMP_IQ16=<path>  write the FM-modulated int16 I/Q (replay / external TX)
 *   ODJI_DUMP_CVBS=<path>  write the composite baseband, int16 (drive any analog TX)
 *   ODJI_DUMP_PHASE=<path> write the FM-S8 phase bytes (AP8 route replay)
 *   ODJI_DUMP_PAL_PHASE=<path> write PAL FM-S8 phase bytes for offline replay
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fm_cvbs_demod.h"
#include "fm_s8_ap.h"
#include "receiver_policy.h"

#define TWO_PI 6.28318530717958647692

/* Deterministic xorshift32 PRNG + Box-Muller Gaussian noise */
static uint32_t g_rng = 0x13572468u;

/* Optional composite-baseband dump: the same signal an external TX would radiate.
 * int16, one sample per composite sample, 0.0 composite maps to -32768..32767 range. */
static FILE *g_cvbs_dump = NULL;
static inline void dump_cvbs(double cvbs)
{
    int16_t w = (int16_t)((cvbs - 0.5) * 2.0 * 32767.0);
    fwrite(&w, sizeof(w), 1, g_cvbs_dump);
}
static inline float rand_uniform(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return (float)(x & 0x00ffffffu) / (float)0x01000000u;
}

static float rand_gauss(void)
{
    float u1 = rand_uniform();
    float u2 = rand_uniform();
    if (u1 < 1e-6f) u1 = 1e-6f;
    return sqrtf(-2.0f * logf(u1)) * cosf((float)TWO_PI * u2);
}

/* Simple 5x7 uppercase glyphs for synthetic FPV OSD overlay */
static uint8_t glyph_row(char c, int r)
{
    if (r < 0 || r >= 7) return 0;
    switch (c) {
    case 'O': { static const uint8_t g[7]={0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}; return g[r]; }
    case 'D': { static const uint8_t g[7]={0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}; return g[r]; }
    case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0c}; return g[r]; }
    case 'I': { static const uint8_t g[7]={0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case 'A': { static const uint8_t g[7]={0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}; return g[r]; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g[r]; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1f}; return g[r]; }
    case 'G': { static const uint8_t g[7]={0x0e,0x11,0x10,0x17,0x11,0x11,0x0e}; return g[r]; }
    case 'R': { static const uint8_t g[7]={0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}; return g[r]; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0a,0x04}; return g[r]; }
    case '1': { static const uint8_t g[7]={0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case '5': { static const uint8_t g[7]={0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}; return g[r]; }
    case '6': { static const uint8_t g[7]={0x0e,0x10,0x1e,0x11,0x11,0x11,0x0e}; return g[r]; }
    case '8': { static const uint8_t g[7]={0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}; return g[r]; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}; return g[r]; }
    default: return 0;
    }
}

static void draw_osd_text(uint32_t *img, int w, int h, int x0, int y0, const char *s, int scale)
{
    for (int ci = 0; s[ci]; ci++) {
        for (int r = 0; r < 7; r++) {
            uint8_t bits = glyph_row(s[ci], r);
            for (int c = 0; c < 5; c++) {
                if ((bits >> (4 - c)) & 1) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x0 + ci * 6 * scale + c * scale + sx;
                            int py = y0 + r * scale + sy;
                            if (px >= 1 && px < w - 1 && py >= 1 && py < h - 1) {
                                /* Black drop shadow + crisp white FPV OSD foreground */
                                img[(py + 1) * w + (px + 1)] = 0xff000000u;
                                img[py * w + px] = 0xffffffffu;
                            }
                        }
                    }
                }
            }
        }
    }
}

/* Build 640x240 SMPTE color bars + grayscale ramp + FPV OSD reference image */
static void make_ref_image(uint32_t *img)
{
    static const uint32_t bars[8] = {
        0xffebebeb, /* 92% White */
        0xffebeb10, /* Yellow */
        0xff10ebeb, /* Cyan */
        0xff10eb10, /* Green */
        0xffeb10eb, /* Magenta */
        0xffeb1010, /* Red */
        0xff1010eb, /* Blue */
        0xff101010  /* Black */
    };

    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t c;
            if (y < 148) {
                c = bars[(x * 8) / 640];
            } else if (y < 192) {
                int g = (x * 255) / 639;
                c = 0xff000000u | ((uint32_t)g << 16) | ((uint32_t)g << 8) | (uint32_t)g;
            } else {
                /* Dark HUD band with checkerboard patch */
                int blk = ((x / 16) ^ (y / 8)) & 1;
                c = (x > 460 && x < 620 && y > 198 && y < 232)
                        ? (blk ? 0xffe0e0e0u : 0xff202020u)
                        : 0xff182028u;
            }
            img[y * 640 + x] = c;
        }
    }

    /* Center FPV artificial horizon & crosshair */
    for (int x = 240; x <= 400; x++) {
        if (x < 306 || x > 334) {
            img[120 * 640 + x] = 0xffffffffu;
            img[121 * 640 + x] = 0xff000000u;
        }
    }
    for (int y = 104; y <= 136; y++) {
        if (y < 115 || y > 125) {
            img[y * 640 + 320] = 0xffffffffu;
            img[y * 640 + 321] = 0xff000000u;
        }
    }
    draw_osd_text(img, 640, 240, 24, 206, "ODJI ANALOG R1 5658", 2);
    draw_osd_text(img, 640, 240, 320, 206, "15.8V", 2);
}

/* Synthesize `n_fields` of FM-modulated NTSC or PAL I/Q (int16 interleaved).
 * burst_scale attenuates the whole subcarrier band (burst + active chroma), modelling
 * a radio chain that rolls off it.  interlaced alternates 262.5-line fields and a
 * one-line source offset.  pal selects 625i/50 with a swinging burst. */
static int16_t *synthesize_fm_iq_std(const uint32_t *ref_img, uint32_t fs,
                                     int n_fields, float snr_db, float lo_off_hz,
                                     float dev_hz, int fading, float burst_scale,
                                     int interlaced, int pal, uint32_t *out_count)
{
    const double line_dur = pal ? (1.0 / 15625.0) : (1.0 / 15734.2657);
    const double fsc      = pal ? 4433618.75 : 3579545.45;
    const int lines_per_field = pal ? 312 : 262;
    const double field_lines = pal ? 312.5 : (interlaced ? 262.5 : 262.0);
    const int active_h = pal ? 288 : 240;
    const double first_active = pal ? 23.0 : 20.0;
    const double act_start = pal ? 10.5 : 9.6;
    const double act_end   = pal ? 62.5 : 62.0;
    const double act_dur   = act_end - act_start;
    const uint32_t total_samples =
        (uint32_t)((double)n_fields * field_lines * line_dur * fs) + 2048u;

    int16_t *iq = (int16_t *)malloc((size_t)total_samples * 2u * sizeof(int16_t));
    if (!iq) return NULL;

    /* Signal amplitude ~ 9000 (comfortable headroom in int16), noise sigma from SNR */
    const double sig_amp = 9000.0;
    const double noise_sigma = sig_amp / pow(10.0, (double)snr_db / 20.0) * 0.70710678;

    double phase = 0.0;
    uint32_t n = 0;

    for (int fld = 0; fld < n_fields; fld++) {
        double base = (double)fld * field_lines;
        for (int line = 0; line < lines_per_field; line++) {
            double t0 = (base + (double)line) * line_dur;
            double t1 = (base + (double)line +
                         (((interlaced || pal) && line == lines_per_field - 1) ? 1.5 : 1.0)) * line_dur;
            uint32_t s0 = (uint32_t)(t0 * fs);
            uint32_t s1 = (uint32_t)(t1 * fs);
            if (s1 > total_samples) s1 = total_samples;

            int active_y = (int)((double)line - first_active +
                                 ((interlaced && (fld & 1)) ? 1 : 0));
            int odd_line = (line & 1);

            for (uint32_t s = s0; s < s1; s++) {
                double t_abs = (double)s / (double)fs;
                double t_us  = (t_abs - t0) * 1e6;
                double cvbs  = 0.286; /* blanking = 0.286 (40 IRE above sync tip) */

                if (line < 3) {
                    /* Vertical sync broad pulses (27.3 us low, 4.5 us high, twice per line) */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 27.1) ? 0.0 : 0.286;
                } else if (line < 6) {
                    /* Equalizing pulses */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 2.3) ? 0.0 : 0.286;
                } else {
                    if (t_us < 4.7) {
                        cvbs = 0.0; /* H-sync tip */
                    } else if (t_us >= 5.3 && t_us < 7.8) {
                        /* NTSC burst at 180 deg; PAL swings the burst +-45 deg per line */
                        double ph_b = TWO_PI * fsc * (t_us * 1e-6);
                        if (pal) ph_b += TWO_PI * (odd_line ? 45.0 : -45.0) / 360.0;
                        cvbs = 0.286 - 0.143 * burst_scale * cos(ph_b);
                    } else if (t_us >= act_start && t_us < act_end &&
                               active_y >= 0 && active_y < active_h) {
                        int px = (int)(((t_us - act_start) / act_dur) * 640.0);
                        if (px < 0) px = 0;
                        if (px >= 640) px = 639;
                        uint32_t argb = ref_img[active_y * 640 + px];
                        double r = ((argb >> 16) & 0xff) / 255.0;
                        double g = ((argb >>  8) & 0xff) / 255.0;
                        double b = ((argb >>  0) & 0xff) / 255.0;
                        double Y =  0.299 * r + 0.587 * g + 0.114 * b;
                        double U = -0.14713 * r - 0.28886 * g + 0.436 * b;
                        double V =  0.615 * r - 0.51499 * g - 0.10001 * b;
                        double ph_c = TWO_PI * fsc * (t_us * 1e-6);
                        /* PAL flips V on the same lines where the burst swings. */
                        double chroma = (pal && odd_line)
                                            ? (U * cos(ph_c) + V * sin(ph_c))
                                            : (U * cos(ph_c) - V * sin(ph_c));
                        cvbs = 0.286 + 0.714 * (Y + burst_scale * chroma);
                    }
                }

                if (g_cvbs_dump) dump_cvbs(cvbs);

                /* Map composite [0.0 .. 1.0] -> FM deviation [-dev_hz .. +dev_hz] + LO offset */
                double inst_freq = (double)lo_off_hz + (cvbs - 0.5) * 2.0 * (double)dev_hz;
                phase += TWO_PI * inst_freq / (double)fs;
                if (phase > TWO_PI)  phase -= TWO_PI;
                if (phase < -TWO_PI) phase += TWO_PI;

                /* Optional multipath envelope fading (+/-35% @ 190 Hz) */
                double amp = sig_amp;
                if (fading) {
                    amp *= (1.0 + 0.35 * sin(TWO_PI * 190.0 * t_abs));
                }

                double si = amp * cos(phase) + noise_sigma * (double)rand_gauss();
                double sq = amp * sin(phase) + noise_sigma * (double)rand_gauss();
                if (si >  32767.0) si =  32767.0;
                if (si < -32768.0) si = -32768.0;
                if (sq >  32767.0) sq =  32767.0;
                if (sq < -32768.0) sq = -32768.0;
                iq[2u * s]     = (int16_t)si;
                iq[2u * s + 1] = (int16_t)sq;
                n = s + 1;
            }
        }
    }

    *out_count = n;
    return iq;
}

static int16_t *synthesize_ntsc_fm_iq_opt(const uint32_t *ref_img, uint32_t fs,
                                          int n_fields, float snr_db, float lo_off_hz,
                                          float dev_hz, int fading, float burst_scale,
                                          int interlaced, uint32_t *out_count)
{
    return synthesize_fm_iq_std(ref_img, fs, n_fields, snr_db, lo_off_hz, dev_hz,
                                fading, burst_scale, interlaced, 0, out_count);
}

static int16_t *synthesize_pal_fm_iq(const uint32_t *ref_img, uint32_t fs,
                                     int n_fields, float snr_db, float lo_off_hz,
                                     float dev_hz, int fading, uint32_t *out_count)
{
    return synthesize_fm_iq_std(ref_img, fs, n_fields, snr_db, lo_off_hz, dev_hz,
                                fading, 1.0f, 0, 1, out_count);
}

static int16_t *synthesize_ntsc_fm_iq(const uint32_t *ref_img, uint32_t fs,
                                      int n_fields, float snr_db, float lo_off_hz,
                                      float dev_hz, int fading, uint32_t *out_count)
{
    return synthesize_ntsc_fm_iq_opt(ref_img, fs, n_fields, snr_db, lo_off_hz,
                                     dev_hz, fading, 1.0f, 0, out_count);
}

/* Convert synthetic int16 I/Q to AP FM-S8 phase bytes (127 codes == pi). */
static int8_t *iq_to_fm_s8(const int16_t *iq, uint32_t n)
{
    int8_t *ph = (int8_t *)malloc(n ? n : 1u);
    if (!ph || n == 0) return ph;
    int16_t pi = iq[0], pq = iq[1];
    ph[0] = 0;
    for (uint32_t k = 1; k < n; k++) {
        int16_t ci = iq[2u * k], cq = iq[2u * k + 1u];
        ph[k] = odji_fm_s8_phase(pi, pq, ci, cq);
        pi = ci;
        pq = cq;
    }
    return ph;
}

/* Convert synthetic int16 I/Q to int8 I/Q (HOST8 route). */
static int8_t *iq16_to_i8(const int16_t *iq, uint32_t n, int shift)
{
    int8_t *out = (int8_t *)malloc(n ? 2u * n : 1u);
    if (!out || n == 0) return out;
    for (uint32_t k = 0; k < 2u * n; k++) {
        int32_t v = (int32_t)iq[k] >> shift;
        if (v > 127) v = 127;
        if (v < -128) v = -128;
        out[k] = (int8_t)v;
    }
    return out;
}

static double compute_luma_psnr_h(const uint32_t *ref, const uint32_t *got, int h)
{
    double mse = 0.0;
    int cnt = 0;
    /* Evaluate inner crop [10..h-10] x [20..620] to exclude 1-2 px edge blanking */
    for (int y = 10; y < h - 10; y++) {
        for (int x = 20; x < 620; x++) {
            uint32_t a = ref[y * 640 + x];
            uint32_t b = got[y * 640 + x];
            double ya = 0.299 * ((a >> 16) & 0xff) + 0.587 * ((a >> 8) & 0xff) + 0.114 * (a & 0xff);
            double yb = 0.299 * ((b >> 16) & 0xff) + 0.587 * ((b >> 8) & 0xff) + 0.114 * (b & 0xff);
            double d = ya - yb;
            mse += d * d;
            cnt++;
        }
    }
    mse /= (double)cnt;
    if (mse < 1e-6) return 99.0;
    return 10.0 * log10((255.0 * 255.0) / mse);
}

static double compute_luma_psnr(const uint32_t *ref, const uint32_t *got)
{
    return compute_luma_psnr_h(ref, got, 240);
}

static void pixel_uv(uint32_t c, double *u, double *v)
{
    double r = ((c >> 16) & 0xff) / 255.0;
    double g = ((c >>  8) & 0xff) / 255.0;
    double b = ( c        & 0xff) / 255.0;
    *u = -0.14713 * r - 0.28886 * g + 0.436 * b;
    *v =  0.61500 * r - 0.51499 * g - 0.10001 * b;
}

/* Mean |dU| + |dV| over the colour-bar area: how far the decoded chroma is from the reference. */
static double compute_chroma_mae(const uint32_t *ref, const uint32_t *got)
{
    double acc = 0.0;
    int cnt = 0;
    for (int y = 10; y < 140; y += 2) {
        for (int x = 20; x < 620; x += 3) {
            double ur, vr, ug, vg;
            pixel_uv(ref[y * 640 + x], &ur, &vr);
            pixel_uv(got[y * 640 + x], &ug, &vg);
            acc += fabs(ur - ug) + fabs(vr - vg);
            cnt++;
        }
    }
    return cnt ? acc / (double)cnt : 0.0;
}

/* Mean |U| + |V|: near zero means a grey (colour-killed) picture. */
static double compute_chroma_energy(const uint32_t *img)
{
    double acc = 0.0;
    int cnt = 0;
    for (int y = 10; y < 140; y += 2) {
        for (int x = 20; x < 620; x += 3) {
            double u, v;
            pixel_uv(img[y * 640 + x], &u, &v);
            acc += fabs(u) + fabs(v);
            cnt++;
        }
    }
    return cnt ? acc / (double)cnt : 0.0;
}

static void save_quad_ppm(const char *path,
                          const uint32_t *p00, const uint32_t *p01,
                          const uint32_t *p10, const uint32_t *p11)
{
    const int W = 1280, H = 480;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    uint8_t row[1280 * 3];
    for (int y = 0; y < H; y++) {
        const uint32_t *left  = (y < 240) ? &p00[y * 640] : &p10[(y - 240) * 640];
        const uint32_t *right = (y < 240) ? &p01[y * 640] : &p11[(y - 240) * 640];
        for (int x = 0; x < 640; x++) {
            uint32_t c0 = left[x];
            uint32_t c1 = right[x];
            row[x * 3 + 0] = (c0 >> 16) & 0xff;
            row[x * 3 + 1] = (c0 >>  8) & 0xff;
            row[x * 3 + 2] = (c0 >>  0) & 0xff;
            row[(x + 640) * 3 + 0] = (c1 >> 16) & 0xff;
            row[(x + 640) * 3 + 1] = (c1 >>  8) & 0xff;
            row[(x + 640) * 3 + 2] = (c1 >>  0) & 0xff;
        }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

/* Reuse the PAL and NTSC test vectors. Put the signal in the second pair
 * of each record, split mid-line, and compare all pixels and PLL state. */
static int check_strided(const fm_cvbs_demod_t *expected, int fields,
                         const int16_t *iq, uint32_t count)
{
    static fm_cvbs_demod_t actual;
    enum { CHUNK = 4093, DC_I = 107, DC_Q = -213 };
    int16_t records[4 * CHUNK];
    fm_cvbs_init(&actual, expected->sample_rate_hz, 1);
    int got = 0;
    for (uint32_t pos = 0; pos < count; pos += CHUNK) {
        uint32_t n = count - pos < CHUNK ? count - pos : CHUNK;
        for (uint32_t k = 0; k < n; k++) {
            records[4 * k]     = INT16_MAX;
            records[4 * k + 1] = INT16_MIN;
            records[4 * k + 2] = iq[2 * (pos + k)] + DC_I;
            records[4 * k + 3] = iq[2 * (pos + k) + 1] + DC_Q;
        }
        got += fm_cvbs_process_i16_strided(&actual, records + 2, n, 4, DC_I, DC_Q);
    }
    if (got != fields || memcmp(expected, &actual, sizeof(actual)) != 0) {
        fprintf(stderr, "FAIL strided I/Q std=%d fields=%d/%d\n", expected->detected_std, got, fields);
        return 1;
    }

    /* Check both saturation limits, including the all -32768 dot product. */
    const int16_t limits[] = { INT16_MIN, INT16_MIN, INT16_MIN, INT16_MIN };
    fm_cvbs_process_i16_strided(&actual, limits, 2, 2, 100, 100);
    if (actual.prev_i != INT16_MIN || actual.prev_q != INT16_MIN) return 1;
    fm_cvbs_process_i16_strided(&actual, limits, 1, 0, INT32_MIN, INT32_MIN);
    if (actual.prev_i != INT16_MAX || actual.prev_q != INT16_MAX) return 1;
    printf("STRIDED I/Q std=%d: same fields, framebuffer and state\n", expected->detected_std);
    return 0;
}

/* AP8 carries one phase byte per sample. At either rate a low-latency
 * block spans 8.53 ms, less than one NTSC field. Before any clock gating,
 * each completed field must be visible in a separate push. */
static void count_field(void *arg)
{
    (*(unsigned *)arg)++;
}

/* Test 22: resume at different phases after losing a field boundary.
 * The third field is the first complete one at both rates.
 * Measure positions in delivered I/Q pairs. */
static int check_resume_phases(const int16_t *iq, uint32_t count,
                               const uint32_t *ref, cvbs_std_t std, uint32_t rate)
{
    const int pal = std == CVBS_STD_PAL;
    const int height = pal ? 288 : 240;
    const int lines = pal ? 312 : 262; /* allow the extra half-line edge */
    /* Both rates have integral samples per field (50 or 60000/1001 Hz). */
    const uint32_t field = pal ? rate / 50u : rate / 60000u * 1001u;
    const uint32_t prefix = rate / 250u; /* 4 ms */
    const uint32_t margin = rate / 30000u; /* first broad pulse, before active video */
    const uint32_t tolerance = rate / 120000u; /* 128 samples at 15.36 MSPS */
    /* Start after the broad pulses, in active video, or just at V-sync. */
    const uint32_t phases[] = {8 * margin, field / 4, field / 2, 3 * field / 4, field - 1, field};
    const char *name = pal ? "PAL" : "NTSC";
    static fm_cvbs_demod_t d;
    if (!iq || count < 3 * field + margin) {
        fprintf(stderr, "FAIL TEST22 %s rate=%u short fixture\n", name, rate);
        return 1;
    }
    int failures = 0;
    for (int known = 0; known <= 1; ++known) {
        for (size_t i = 0; i < sizeof phases / sizeof phases[0]; ++i) {
            uint32_t start = field + phases[i];
            uint32_t tail = 2 * field - start;
            unsigned callbacks = 0;
            fm_cvbs_init(&d, rate, rate == 15360000u);
            fm_cvbs_set_std(&d, std);
            d.on_synced_field = count_field;
            d.field_context = &callbacks;
            fm_cvbs_push_i16(&d, iq, prefix, 1);
            if (known) fm_cvbs_set_gap(&d, start - prefix);
            int partial = fm_cvbs_push_i16(&d, iq + 2 * start, tail + field, 3);
            uint64_t first = d.last_vsync_pos;
            unsigned early = callbacks;
            int complete = fm_cvbs_push_i16(&d, iq + 2 * (3 * field), margin, 4);
            double psnr = compute_luma_psnr_h(ref, d.fb, height);
            printf("TEST22 %s %s phase=%u early=%u synced=%u resume_samples=%llu"
                   " psnr=%.2f dB rate=%u height=%d lines=%d callbacks=%u\n",
                   name, known ? "known" : "unknown", phases[i], early, d.synced_fields,
                   (unsigned long long)(d.last_vsync_pos - prefix), psnr, rate, d.out_h,
                   d.lines_last_field, callbacks);
            if (partial || early || complete != 1 || callbacks != 1 || d.synced_fields != 1 ||
                d.frames_completed != 1 || d.detected_std != std || d.out_h != height ||
                d.lines_last_field < lines || d.lines_last_field > lines + 1 ||
                d.relock_row_offset || d.gap_missing_samples ||
                first < prefix + tail || first >= prefix + tail + margin ||
                d.last_vsync_pos < prefix + tail + field ||
                d.vsync_gap_samples < field - tolerance || d.vsync_gap_samples > field + tolerance ||
                d.sample_pos != prefix + tail + field + margin || psnr < 20.0) {
                fprintf(stderr, "FAIL TEST22 %s rate=%u known=%d phase=%u\n", name, rate, known, phases[i]);
                failures++;
            }
        }
    }
    return failures;
}

/* Test 23: the first complete field tells AUTO which geometry to use.
 * Publish it only if that geometry was already in use. */
static int check_auto_resume(const uint32_t *ref, int pal, uint32_t rate)
{
    static fm_cvbs_demod_t d;
    const cvbs_std_t std = pal ? CVBS_STD_PAL : CVBS_STD_NTSC;
    const int height = pal ? 288 : 240;
    const uint32_t field = pal ? rate / 50u : rate / 60000u * 1001u;
    const uint32_t prefix = rate / 250u, margin = rate / 30000u;
    const int color = rate == 15360000u;
    uint32_t count = 0;
    int16_t *iq = synthesize_fm_iq_std(ref, rate, 6, 22.0f, 90000.0f,
                                       color ? 4000000.0f : 2500000.0f,
                                       1, 1.0f, 1, pal, &count);
    if (!iq || count < 5 * field + margin) {
        free(iq);
        fprintf(stderr, "FAIL TEST23 short fixture\n");
        return 1;
    }
    int failures = 0;
    for (int initial_pal = 0; initial_pal <= 1; ++initial_pal)
    for (int odd = 0; odd <= 1; ++odd)
    for (int known = 0; known <= 1; ++known) {
        unsigned callbacks = 0;
        fm_cvbs_init(&d, rate, color);
        if (initial_pal) {
            fm_cvbs_set_std(&d, CVBS_STD_PAL);
            fm_cvbs_set_std(&d, CVBS_STD_AUTO);
        }
        d.on_synced_field = count_field;
        d.field_context = &callbacks;
        int partial = fm_cvbs_push_i16(&d, iq, prefix, 1);
        uint32_t boundary = (2 + odd) * field;
        uint32_t start = boundary - field / 2;
        if (known) fm_cvbs_set_gap(&d, start - prefix);
        partial += fm_cvbs_push_i16(&d, iq + 2 * start, field / 2 + field, 3);
        unsigned early = callbacks;
        int changed = initial_pal != pal;
        uint32_t end = boundary + field;
        int first = fm_cvbs_push_i16(&d, iq + 2 * end, margin, 4);
        int bad = partial || early || first != !changed || callbacks != (unsigned)first ||
                  d.frames_completed != callbacks || d.synced_fields != callbacks ||
                  d.detected_std != std || d.out_h != height;
        int published = first;
        if (changed) {
            published = fm_cvbs_push_i16(&d, iq + 2 * (end + margin), field, 5);
            end += field;
        }
        /* The generator shifts the source by one row on odd fields. */
        double psnr = compute_luma_psnr_h(ref + (odd ^ changed) * 640, d.fb, height);
        printf("TEST23 %s rate=%u initial=%s odd=%d known=%d early=%u first=%d"
               " callbacks=%u height=%d psnr=%.2f dB\n", pal ? "PAL" : "NTSC", rate,
               initial_pal ? "PAL" : "NTSC", odd, known, early, first, callbacks, d.out_h, psnr);
        if (bad || published != 1 || callbacks != 1 || d.synced_fields != 1 ||
            d.frames_completed != 1 || d.detected_std != std || d.out_h != height ||
            d.last_vsync_pos < prefix + end - start || d.last_vsync_pos >= prefix + end - start + margin ||
            d.relock_row_offset || psnr < 20.0) {
            fprintf(stderr, "FAIL TEST23 pal=%d rate=%u initial_pal=%d odd=%d known=%d\n",
                    pal, rate, initial_pal, odd, known);
            failures++;
        }
    }
    free(iq);
    return failures;
}

static int check_ap8_chunks(const int8_t *ph, uint32_t count, uint32_t rate, uint32_t block)
{
    static fm_cvbs_demod_t whole, split;
    fm_cvbs_init(&whole, rate, 1);
    fm_cvbs_init(&split, rate, 1);
    int expected = fm_cvbs_push_phase_i8(&whole, ph, count, 1);
    uint32_t seq = 0;
    int fields = 0, updates = 0;
    unsigned callbacks = 0;
    for (uint32_t off = 0; off < count; off += block) {
        uint32_t n = count - off < block ? count - off : block;
        uint32_t before = split.frames_completed;
        fields += fm_cvbs_push_phase_stream(&split, ph + off, n, ++seq, count_field, &callbacks);
        if (split.frames_completed != before) updates++;
    }
    int same = memcmp(whole.fb, split.fb, sizeof whole.fb) == 0;
    printf("AP8 rate=%u block=%u fields=%d/%d updates=%d same_fb=%d\n",
           rate, block, fields, expected, updates, same);
    if (expected < 2 || fields != expected || updates != fields || !same ||
        callbacks != whole.synced_fields || callbacks != (unsigned)expected ||
        whole.frames_completed != split.frames_completed || split.sample_pos != count) {
        fprintf(stderr, "FAIL AP8 low-latency chunks at %u Hz\n", rate);
        return 1;
    }
    /* After an unknown gap at 4 ms, the pulse near 16.7 ms establishes
     * position only. The first complete NTSC field ends near 33.3 ms. */
    fm_cvbs_init(&split, rate, 1);
    callbacks = 0;
    uint32_t ms = rate / 1000u;
    if (count < 35 * ms) return 1;
    fm_cvbs_push_phase_stream(&split, ph, ms, 1, count_field, &callbacks);
    fm_cvbs_push_phase_stream(&split, ph + 4 * ms, 16 * ms, 3, count_field, &callbacks);
    unsigned premature = callbacks;
    fm_cvbs_push_phase_stream(&split, ph + 20 * ms, 15 * ms, 4, count_field, &callbacks);
    printf("AP8 resume rate=%u partial=%u through_35ms=%u\n", rate, premature, callbacks);
    if (premature || callbacks != 1 || split.synced_fields != 1) {
        fprintf(stderr, "FAIL AP8 first post-gap field at %u Hz\n", rate);
        return 1;
    }
    return 0;
}

/* Degradation sweep: the published "where does colour let go, where does luma
 * hold" curve.  Runs NTSC 15.36 MSPS at 30..0 dB in 1 dB steps and writes one
 * CSV row per point.  Enabled by ODJI_SWEEP_CSV=<path>; no hardware needed. */
static int run_sweep(const char *csv_path)
{
    static uint32_t ref[640 * 240];
    make_ref_image(ref);
    FILE *f = fopen(csv_path, "w");
    if (!f) return 1;
    fprintf(f, "snr_db,psnr_luma,chroma_mae,color_locked,chroma_gain,est_snr_db,chroma_stage,hsync\n");
    for (int snr = 30; snr >= 0; snr--) {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref, 15360000u, 3, (float)snr, 0.0f,
                                            4000000.0f, 0, &nsamp);
        if (!iq) break;
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr(ref, d.fb);
        double mae = compute_chroma_mae(ref, d.fb);
        fprintf(f, "%d,%.2f,%.3f,%d,%.2f,%.1f,%d,%u\n",
                snr, psnr, mae, d.color_locked, d.chroma_gain,
                d.est_snr_db, d.chroma_stage, d.hsync_count);
        free(iq);
    }
    fclose(f);
    printf("sweep written: %s (NTSC 15.36 MSPS, 30..0 dB, no fading)\n", csv_path);
    return 0;
}

int main(int argc, char **argv)
{
    const char *ppm_out = (argc > 1) ? argv[1] : NULL;
    const char *sweep_csv = getenv("ODJI_SWEEP_CSV");
    if (sweep_csv) return run_sweep(sweep_csv);

    static uint32_t ref_img[640 * 240];
    static uint32_t out_25db[640 * 240];
    static uint32_t out_10db[640 * 240];
    static uint32_t out_768m[640 * 240];
    double mae_norm = 0.0;   /* progressive-baseline chroma error, set by TEST1 */
    make_ref_image(ref_img);

    int failures = 0;

    /* Test 1: 15.36 MSPS, 25 dB SNR, color ON, +180 kHz LO offset, +/-35% fading */
    {
        uint32_t nsamp = 0;
        const char *dump_cvbs_path = getenv("ODJI_DUMP_CVBS");
        if (dump_cvbs_path) g_cvbs_dump = fopen(dump_cvbs_path, "wb");
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        if (g_cvbs_dump) { fclose(g_cvbs_dump); g_cvbs_dump = NULL; }
        const char *dump_iq = getenv("ODJI_DUMP_IQ16");
        if (dump_iq) {
            FILE *df = fopen(dump_iq, "wb");
            if (df) {
                for (uint32_t k = 0; k < nsamp; k++) {
                    int16_t w[4] = { iq[2u * k], iq[2u * k + 1u], 0, 0 };
                    fwrite(w, sizeof(int16_t), 4, df);
                }
                fclose(df);
            }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_25db, d.fb, sizeof(out_25db));
        double psnr = compute_luma_psnr(ref_img, out_25db);
        mae_norm = compute_chroma_mae(ref_img, out_25db);
        double ms_per_field = dt / 3.0;

        printf("TEST1 15.36M 25dB COLOR+FADE+180kHz: fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB chroma_mae=%.3f time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, mae_norm, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || d.vsync_count < 2 || !d.color_locked || psnr < 22.0) {
            fprintf(stderr, "FAIL TEST1\n");
            failures++;
        }
        failures += check_strided(&d, fields, iq, nsamp);
        free(iq);
    }

    /* Test 2: 15.36 MSPS, 10 dB SNR (snowy long-range FPV) */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 10.0f, -120000.0f, 4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        memcpy(out_10db, d.fb, sizeof(out_10db));
        double psnr = compute_luma_psnr(ref_img, out_10db);

        printf("TEST2 15.36M 10dB SNOWY FPV:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr);
        if (fields < 2 || d.hsync_count < 550 || psnr < 14.0) {
            fprintf(stderr, "FAIL TEST2\n");
            failures++;
        }
        free(iq);
    }

    /* Test 3: 7.68 MSPS (bw_code=3, 30.72 MB/s raw 1-ant), 22 dB SNR, luma */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 22.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 0);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_768m, d.fb, sizeof(out_768m));
        double psnr = compute_luma_psnr(ref_img, out_768m);
        double ms_per_field = dt / 3.0;

        printf("TEST3  7.68M 22dB BW3 LUMA:          fields=%d hsync=%u vsync=%u psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || psnr < 20.0) {
            fprintf(stderr, "FAIL TEST3\n");
            failures++;
        }
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        failures += check_ap8_chunks(ph, nsamp, 7680000u, odji_ap8_block(1, 1));
        free(ph);
        free(iq);
    }

    /* Test 4: AP FM-S8 route — integer phase LUT + E3T baseband pipeline */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        const char *dump_ph = getenv("ODJI_DUMP_PHASE");
        if (dump_ph) {
            FILE *df = fopen(dump_ph, "wb");
            if (df) { fwrite(ph, 1, nsamp, df); fclose(df); }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_phase_i8(&d, ph, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST4 15.36M AP8 LUT PHASE:          fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST4\n");
            failures++;
        }
        failures += check_ap8_chunks(ph, nsamp, 15360000u, odji_ap8_block(1, 0));
        free(ph);
        free(iq);
    }

    /* Test 5: HOST8 route — 7.68 MSPS int8 I/Q + E3T discriminator */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 25.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        int8_t *iq8 = iq16_to_i8(iq, nsamp, 8);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i8(&d, iq8, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST5  7.68M HOST8 INT8 I/Q:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST5\n");
            failures++;
        }
        free(iq8);
        free(iq);
    }

    /* Test 6: AP8 split-block continuity — one long buffer vs 4 KiB chunks */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        fm_cvbs_demod_t d_whole, d_split;
        fm_cvbs_init(&d_whole, 15360000u, 1);
        fm_cvbs_init(&d_split, 15360000u, 1);
        int fields_w = fm_cvbs_process_phase_i8(&d_whole, ph, nsamp);
        int fields_s = 0;
        for (uint32_t off = 0; off < nsamp; off += 4096u) {
            uint32_t n = nsamp - off;
            if (n > 4096u) n = 4096u;
            fields_s += fm_cvbs_process_phase_i8(&d_split, ph + off, n);
        }
        double psnr = compute_luma_psnr(ref_img, d_split.fb);
        int same = memcmp(d_whole.fb, d_split.fb, sizeof(d_whole.fb)) == 0;
        printf("TEST6 AP8 SPLIT 4K BLOCKS:           fields=%d/%d same_fb=%d hsync=%u psnr=%.2fdB\n",
               fields_w, fields_s, same, d_split.hsync_count, psnr);
        if (fields_w != fields_s || !same || d_split.hsync_count < 550 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST6\n");
            failures++;
        }
        free(ph);
        free(iq);
    }

    /* Test 7: weak chroma band — burst + active chroma at 35% (a real radio chain
     * rolls off 3.58 MHz).  The relative killer must still lock and restore saturation. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq_opt(ref_img, 15360000u, 3, 25.0f, 180000.0f,
                                                4000000.0f, 1, 0.35f, 0, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double mae  = compute_chroma_mae(ref_img, d.fb);
        double eng  = compute_chroma_energy(d.fb);
        printf("TEST7 WEAK BURST 35%%:                fields=%d color=%d psnr=%.2fdB chroma_mae=%.3f (nom %.3f) chroma=%.3f\n",
               fields, d.color_locked, psnr, mae, mae_norm, eng);
        if (fields < 2 || !d.color_locked || psnr < 22.0 || mae > mae_norm * 1.5 + 0.02 || eng < 0.12) {
            fprintf(stderr, "FAIL TEST7\n");
            failures++;
        }
        free(iq);
    }

    /* Test 8: capture gap — 4 ms of samples dropped mid-field, as between two USB
     * windows.  Lines after the gap must be placed from the next V-sync, not at a
     * guessed row.  Compared against the same stream without the reset. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f,
                                            4000000.0f, 1, &nsamp);
        uint32_t cut = (uint32_t)(1.5 * 262.0 * (15360000.0 / 15734.2657));
        uint32_t gap = 15360000u / 250u;          /* 4 ms */
        uint32_t tail = 15360000u / 125u;         /* 8 ms */
        if (cut + gap + tail > nsamp) { gap = 0; tail = 0; }

        fm_cvbs_demod_t d_bad, d_ok;
        fm_cvbs_init(&d_bad, 15360000u, 1);
        fm_cvbs_init(&d_ok, 15360000u, 1);

        fm_cvbs_process_i16(&d_bad, iq, cut);
        fm_cvbs_process_i16(&d_bad, iq + 2u * (cut + gap), tail);

        fm_cvbs_process_i16(&d_ok, iq, cut);
        fm_cvbs_reset_line(&d_ok);
        fm_cvbs_process_i16(&d_ok, iq + 2u * (cut + gap), tail);

        double psnr_bad = compute_luma_psnr(ref_img, d_bad.fb);
        double psnr_ok  = compute_luma_psnr(ref_img, d_ok.fb);
        printf("TEST8 CAPTURE GAP 4ms:               psnr_placed=%.2fdB psnr_unplaced=%.2fdB staged=%d vbi=%u\n",
               psnr_ok, psnr_bad, d_ok.stage_n, d_ok.vbi_blanked);
        if (gap == 0 || psnr_ok < 20.0 || psnr_ok < psnr_bad + 1.0) {
            fprintf(stderr, "FAIL TEST8\n");
            failures++;
        }
        free(iq);
    }

    /* Test 9: interlaced input — 262.5-line fields with a one-line source offset. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq_opt(ref_img, 15360000u, 4, 25.0f, 180000.0f,
                                                4000000.0f, 1, 1.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double mae  = compute_chroma_mae(ref_img, d.fb);
        printf("TEST9 INTERLACED 262.5:              fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB chroma_mae=%.3f vbi=%u\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, mae, d.vbi_blanked);
        if (fields < 3 || d.hsync_count < 800 || d.vsync_count < 3 || !d.color_locked ||
            psnr < 20.0 || mae > mae_norm * 1.4 + 0.02) {
            fprintf(stderr, "FAIL TEST9\n");
            failures++;
        }
        failures += check_resume_phases(iq, nsamp, ref_img, CVBS_STD_NTSC, 15360000u);
        free(iq);
    }

#ifdef ODJI_FM_CVBS_TEST
    /* Test 10: vertical-interval blanking — a half-line pulse at 32.3 us inside the
     * drawn area must come out black, not as a torn row. */
    {
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 0);
        d.detected_std = CVBS_STD_NTSC;
        d.hsync_locked = 1;
        d.cur_line = 20;                 /* row 0 */
        const float us = 15.36f;         /* samples per us */
        d.line_len = (int)(63.5f * us);
        for (int i = 0; i < d.line_len; i++) {
            float t = (float)i / us;
            float v;
            if (t < 4.7f) v = -1.0f;                 /* H-sync */
            else if (t < 9.4f) v = -0.428f;          /* blanking */
            else v = 0.0f;                           /* active picture */
            d.line_buf[i] = v;
        }
        fm_cvbs_decode_line_test(&d);
        int normal_nonblack = (d.fb[0] != 0xff000000u);

        for (int i = (int)(32.3f * us); i < (int)(33.5f * us); i++) d.line_buf[i] = -1.0f;
        d.cur_line = 20;
        fm_cvbs_decode_line_test(&d);
        int vbi_black = (d.fb[0] == 0xff000000u);

        printf("TEST10 VBI LINE BLANKING:            normal_nonblack=%d vbi_black=%d vbi=%u\n",
               normal_nonblack, vbi_black, d.vbi_blanked);
        if (!normal_nonblack || !vbi_black || d.vbi_blanked < 1) {
            fprintf(stderr, "FAIL TEST10\n");
            failures++;
        }
    }
#endif

    /* Test 11: windowed feeding — the daemon hands the demod one capture window at a
     * time and calls fm_cvbs_reset_line() first.  Contiguous windows must decode as
     * well as one long buffer. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f,
                                            4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d_win;
        fm_cvbs_init(&d_win, 15360000u, 1);
        const uint32_t win = 15360000u / 60u;      /* 16.67 ms */
        for (uint32_t off = 0; off < nsamp; off += win) {
            uint32_t n = nsamp - off;
            if (n > win) n = win;
            fm_cvbs_reset_line(&d_win);
            fm_cvbs_process_i16(&d_win, iq + 2u * off, n);
        }
        double psnr_win  = compute_luma_psnr(ref_img, d_win.fb);
        double psnr_whole = compute_luma_psnr(ref_img, out_25db);
        printf("TEST11 WINDOWED 16.7ms + RESET:      psnr_windowed=%.2fdB psnr_whole=%.2fdB\n",
               psnr_win, psnr_whole);
        if (psnr_win < psnr_whole - 1.5 || psnr_win < 22.0) {
            fprintf(stderr, "FAIL TEST11\n");
            failures++;
        }
        free(iq);
    }

    /* Test 12: PAL 625i/50 with a swinging burst — V must be unswung per line, not
     * demodulated as NTSC (which would give alternating hues). */
    {
        static uint32_t ref_pal[640 * 288];
        for (int y = 0; y < 288; y++)
            for (int x = 0; x < 640; x++)
                ref_pal[y * 640 + x] = ref_img[((y * 240) / 288) * 640 + x];

        uint32_t nsamp = 0;
        /* PAL test image for an external TX / offline decoder:
         *   ODJI_DUMP_PAL_CVBS=<path>  composite baseband, int16 @ 15.36 MSPS
         *   ODJI_DUMP_PAL_IQ16=<path>  FM I/Q as [I,Q,0,0] int16 (same as NTSC dump)
         */
        const char *dump_pal_cvbs = getenv("ODJI_DUMP_PAL_CVBS");
        if (dump_pal_cvbs) g_cvbs_dump = fopen(dump_pal_cvbs, "wb");
        int16_t *iq = synthesize_pal_fm_iq(ref_pal, 15360000u, 4, 25.0f, 120000.0f,
                                           4000000.0f, 1, &nsamp);
        if (g_cvbs_dump) { fclose(g_cvbs_dump); g_cvbs_dump = NULL; }
        const char *phase_path = getenv("ODJI_DUMP_PAL_PHASE");
        if (phase_path) {
            int8_t *ph = iq_to_fm_s8(iq, nsamp);
            FILE *df = ph ? fopen(phase_path, "wbx") : NULL;
            int ok = df && fwrite(ph, 1, nsamp, df) == nsamp;
            if (df && fclose(df)) ok = 0;
            free(ph);
            if (!ok) { fprintf(stderr, "FAIL writing PAL phase fixture\n"); failures++; }
        }
        const char *dump_pal_iq = getenv("ODJI_DUMP_PAL_IQ16");
        if (dump_pal_iq) {
            FILE *df = fopen(dump_pal_iq, "wb");
            if (df) {
                for (uint32_t k = 0; k < nsamp; k++) {
                    int16_t w[4] = { iq[2u * k], iq[2u * k + 1u], 0, 0 };
                    fwrite(w, sizeof(int16_t), 4, df);
                }
                fclose(df);
            }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr_h(ref_pal, d.fb, 288);
        double mae  = compute_chroma_mae(ref_pal, d.fb);
        printf("TEST12 PAL 625i SWINGING BURST:      fields=%d std=%d hsync=%u vsync=%u color=%d psnr=%.2fdB chroma_mae=%.3f\n",
               fields, (int)d.detected_std, d.hsync_count, d.vsync_count, d.color_locked, psnr, mae);
        if (fields < 3 || d.detected_std != CVBS_STD_PAL || d.hsync_count < 900 ||
            d.vsync_count < 3 || !d.color_locked || psnr < 20.0 || mae > 0.25) {
            fprintf(stderr, "FAIL TEST12\n");
            failures++;
        }
        failures += check_strided(&d, fields, iq, nsamp);
        { const char *rp = getenv("ODJI_DUMP_PALREF");
          if (rp) { FILE *f = fopen(rp, "wb"); if (f) { fprintf(f, "P6\n640 288\n255\n");
            for (int k=0;k<288*640;k++){ uint32_t c=ref_pal[k];
              unsigned char px[3]={(c>>16)&0xff,(c>>8)&0xff,c&0xff}; fwrite(px,1,3,f);} fclose(f);} } }
        { const char *dp = getenv("ODJI_DUMP_PAL");
          if (dp) { FILE *f = fopen(dp, "wb"); if (f) { fprintf(f, "P6\n640 288\n255\n");
            for (int k=0;k<288*640;k++){ uint32_t c=d.fb[k];
              unsigned char px[3]={(c>>16)&0xff,(c>>8)&0xff,c&0xff}; fwrite(px,1,3,f);} fclose(f);} } }
        free(iq);
    }

    /* Test 13: one scanline of samples lost mid-field.  The picture must stay clean
     * (the PLL re-locks); dropout repair itself is unit-tested in TEST14. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f,
                                            4000000.0f, 1, &nsamp);
        const uint32_t line_s = (uint32_t)(15360000.0 / 15734.2657);
        uint32_t cut = 262u * line_s + 150u * line_s + line_s / 2u;   /* mid-line, field 2 */
        uint32_t drop = line_s;                          /* one line */
        if (cut + drop < nsamp) {
            for (uint32_t k = 0; k < nsamp - cut - drop; k++) {
                iq[2u * (cut + k)]     = iq[2u * (cut + drop + k)];
                iq[2u * (cut + k) + 1] = iq[2u * (cut + drop + k) + 1];
            }
            nsamp -= drop;
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr(ref_img, d.fb);
        printf("TEST13 ONE-LINE DROPOUT:             fields=%d psnr=%.2fdB interp=%u\n",
               fields, psnr, d.interp_rows);
        if (fields < 2 || psnr < 22.0) {
            fprintf(stderr, "FAIL TEST13\n");
            failures++;
        }
        free(iq);
    }

#ifdef ODJI_FM_CVBS_TEST
    /* Test 14: dropout repair blends a two-row hole from its neighbours and leaves a
     * long hole alone. */
    {
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 0);
        d.out_h = 240;
        for (int i = 0; i < 240; i++) d.row_written[i] = 1;
        d.row_written[50] = 0;
        d.row_written[51] = 0;
        for (int x = 0; x < 640; x++) {
            d.fb[49 * 640 + x] = 0xffff0000u;   /* red above */
            d.fb[52 * 640 + x] = 0xff0000ffu;   /* blue below */
        }
        uint32_t before = d.interp_rows;
        fm_cvbs_interp_test(&d);
        uint32_t r50 = (d.fb[50 * 640 + 320] >> 16) & 0xff;
        uint32_t r51 = (d.fb[51 * 640 + 320] >> 16) & 0xff;
        uint32_t b50 = d.fb[50 * 640 + 320] & 0xff;
        uint32_t b51 = d.fb[51 * 640 + 320] & 0xff;
        int ok = (d.interp_rows == before + 2) &&
                 (r50 > r51) && (b50 < b51) &&
                 (r50 > 0) && (r50 < 255) && (b51 > 0) && (b51 < 255);
        printf("TEST14 DROPOUT REPAIR:               rows=%u row50=(%u,%u) row51=(%u,%u) ok=%d\n",
               d.interp_rows - before, r50, b50, r51, b51, ok);
        if (!ok) {
            fprintf(stderr, "FAIL TEST14\n");
            failures++;
        }
    }
#endif

    /* Test 15: forcing PAL must drive geometry and the LO table before decoding,
     * without waiting for auto-detect. */
    {
        static uint32_t ref_pal[640 * 288];
        for (int y = 0; y < 288; y++)
            for (int x = 0; x < 640; x++)
                ref_pal[y * 640 + x] = ref_img[((y * 240) / 288) * 640 + x];

        uint32_t nsamp = 0;
        int16_t *iq = synthesize_pal_fm_iq(ref_pal, 15360000u, 4, 25.0f, 120000.0f,
                                           4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_set_std(&d, CVBS_STD_PAL);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr_h(ref_pal, d.fb, 288);
        printf("TEST15 FORCED PAL:                   fields=%d std=%d out_h=%d hsync=%u color=%d psnr=%.2fdB\n",
               fields, (int)d.detected_std, d.out_h, d.hsync_count, d.color_locked, psnr);
        if (fields < 3 || d.detected_std != CVBS_STD_PAL || d.out_h != 288 ||
            d.hsync_count < 900 || !d.color_locked || psnr < 20.0) {
            fprintf(stderr, "FAIL TEST15\n");
            failures++;
        }
        fm_cvbs_set_std(&d, CVBS_STD_AUTO);
        if (d.force_std != CVBS_STD_AUTO) {
            fprintf(stderr, "FAIL TEST15 auto\n");
            failures++;
        }
        free(iq);
    }

    /* Test 16: forcing NTSC on an NTSC source. */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 0.0f,
                                            4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_set_std(&d, CVBS_STD_NTSC);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double psnr = compute_luma_psnr(ref_img, d.fb);
        printf("TEST16 FORCED NTSC:                  fields=%d std=%d out_h=%d hsync=%u color=%d psnr=%.2fdB\n",
               fields, (int)d.detected_std, d.out_h, d.hsync_count, d.color_locked, psnr);
        if (fields < 2 || d.detected_std != CVBS_STD_NTSC || d.out_h != 240 ||
            d.hsync_count < 600 || psnr < 22.0) {
            fprintf(stderr, "FAIL TEST16\n");
            failures++;
        }
        free(iq);
    }

    /* Test 17: PAL vertical calibration.  A smooth reference cannot see a
     * one-row shift (TEST12 passes at 26.4 dB either way).  Use a step at row
     * 144 plus a single white marker row at 200 and require shift 0. */
    {
        static uint32_t ref_step[640 * 288];
        for (int y = 0; y < 288; y++) {
            int g = (y < 144) ? 40 : 220;
            if (y == 200) g = 255;
            for (int x = 0; x < 640; x++)
                ref_step[y * 640 + x] = 0xff000000u | ((uint32_t)g << 16) |
                                        ((uint32_t)g << 8) | (uint32_t)g;
        }
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_pal_fm_iq(ref_step, 15360000u, 4, 25.0f, 0.0f,
                                           4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double rowmean[288];
        for (int y = 0; y < 288; y++) {
            double sum = 0.0;
            for (int x = 0; x < 640; x++)
                sum += (double)((d.fb[y * 640 + x] >> 16) & 0xffu);
            rowmean[y] = sum / 640.0;
        }
        int best = 0;
        double bestmse = 1e18;
        for (int sh = -6; sh <= 6; sh++) {
            double mse = 0.0;
            int n = 0;
            for (int y = 10; y < 278; y++) {
                int ry = y + sh;
                if (ry < 0 || ry >= 288) continue;
                double want = (ry < 144) ? 40.0 : (ry == 200 ? 255.0 : 220.0);
                double diff = rowmean[y] - want;
                mse += diff * diff;
                n++;
            }
            mse /= (n ? n : 1);
            if (mse < bestmse) { bestmse = mse; best = sh; }
        }
        printf("TEST17 PAL VERTICAL STEP:            fields=%d std=%d shift=%+d mse=%.1f\n",
               fields, (int)d.detected_std, best, bestmse);
        if (fields < 3 || d.detected_std != CVBS_STD_PAL || best != 0) {
            fprintf(stderr, "FAIL TEST17 vertical shift %+d\n", best);
            failures++;
        }
        free(iq);
    }

    /* Test 18: measured line length separates PAL from NTSC without trusting
     * the configured geometry.  PAL is 983.04 samples/line at 15.36 MSPS and
     * NTSC 976.21; line_avg_x100 must land on 98304 / 97621 (+-40 = 0.04 %). */
    {
        static uint32_t ref_flat[640 * 288];
        for (int y = 0; y < 288; y++)
            for (int x = 0; x < 640; x++)
                ref_flat[y * 640 + x] = 0xff000000u | (uint32_t)(40 + (y & 7) * 20) << 16;
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_pal_fm_iq(ref_flat, 15360000u, 16, 30.0f, 0.0f,
                                           4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_process_i16(&d, iq, nsamp);
        int pal_ok = (d.line_avg_x100 >= 98264u && d.line_avg_x100 <= 98344u);
        printf("TEST18 PAL LINE LENGTH:              lines=%u avg_x100=%u (want 98304) %s\n",
               d.line_n, d.line_avg_x100, pal_ok ? "ok" : "FAIL");
        if (!pal_ok) { fprintf(stderr, "FAIL TEST18 pal line_avg=%u\n", d.line_avg_x100); failures++; }
        free(iq);

        iq = synthesize_ntsc_fm_iq(ref_flat, 15360000u, 18, 30.0f, 0.0f,
                                   4000000.0f, 1, &nsamp);
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_process_i16(&d, iq, nsamp);
        int ntsc_ok = (d.line_avg_x100 >= 97581u && d.line_avg_x100 <= 97661u);
        printf("TEST19 NTSC LINE LENGTH:             lines=%u avg_x100=%u (want 97621) %s\n",
               d.line_n, d.line_avg_x100, ntsc_ok ? "ok" : "FAIL");
        if (!ntsc_ok) { fprintf(stderr, "FAIL TEST19 ntsc line_avg=%u\n", d.line_avg_x100); failures++; }
        free(iq);
    }

    /* A free-running line clock also completes fields in noise. It must
     * never trigger the display callback without real sync pulses. */
    {
        static int8_t silence[65536];
        static fm_cvbs_demod_t d;
        unsigned callbacks = 0;
        fm_cvbs_init(&d, 15360000u, 1);
        for (unsigned n = 1; n <= 16; ++n)
            fm_cvbs_push_phase_stream(&d, silence, sizeof silence, n, count_field, &callbacks);
        if (!d.frames_completed || d.synced_fields || callbacks) {
            fprintf(stderr, "FAIL free-running fields flagged as live video\n");
            failures++;
        }
    }

    /* Test 20: continuous PAL in 4 ms windows must match a single push.
     * Also observe a different input with 57 ms of actual loss per gap. */
    {
        static uint32_t ref_gap[640 * 288];
        for (int y = 0; y < 288; y++)
            for (int x = 0; x < 640; x++) {
                int g = 30 + (((x / 40) + (y / 36)) & 1) * 180;
                ref_gap[y * 640 + x] = 0xff000000u | ((uint32_t)g << 16) |
                                       ((uint32_t)g << 8) | (uint32_t)g;
            }
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_pal_fm_iq(ref_gap, 15360000u, 40, 30.0f, 0.0f,
                                           4000000.0f, 1, &nsamp);
        const uint32_t win = 15360000u / 250u;         /* 4 ms */
        const uint32_t gap = 15360000u / 1000u * 57u;
        static fm_cvbs_demod_t whole, d;
        fm_cvbs_init(&whole, 15360000u, 1);
        fm_cvbs_set_std(&whole, CVBS_STD_PAL);
        int expected = fm_cvbs_push_i16(&whole, iq, nsamp, 1);
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_set_std(&d, CVBS_STD_PAL);
        int fields = 0;
        uint32_t seq = 0;
        for (uint32_t off = 0; off < nsamp; off += win) {
            /* off and n count complex pairs, each occupying two int16 words. */
            uint32_t n = nsamp - off < win ? nsamp - off : win;
            fields += fm_cvbs_push_i16(&d, iq + 2u * off, n, ++seq);
        }
        int same = memcmp(whole.fb, d.fb, sizeof d.fb) == 0;
        printf("TEST20 PAL 4ms: windows=%u fields=%d/%d same_fb=%d psnr=%.2f/%.2f dB\n",
               seq, fields, expected, same, compute_luma_psnr_h(ref_gap, d.fb, 288),
               compute_luma_psnr_h(ref_gap, whole.fb, 288));
        if (expected < 38 || fields != expected || d.frames_completed != whole.frames_completed ||
            d.sample_pos != nsamp || !same) {
            fprintf(stderr, "FAIL TEST20 PAL chunk continuity\n");
            failures++;
        }

        /* A missing window must break the sequence in both trials. Only
         * the second declares the lost sample count for row prediction.
         * A partial framebuffer is not a completed field, so report counts
         * only. Recovery under this sparse sampling remains experimental. */
        for (int predict = 0; predict < 2; predict++) {
            fm_cvbs_init(&d, 15360000u, 1);
            fm_cvbs_set_std(&d, CVBS_STD_PAL);
            uint32_t windows = 0;
            for (uint32_t off = 0; off + win <= nsamp; off += win + gap) {
                if (windows) fm_cvbs_set_gap(&d, predict ? gap : 0u);
                fm_cvbs_push_i16(&d, iq + 2u * off, win, 1u + 2u * windows);
                windows++;
                if (d.gap_missing_samples != 0u) {
                    fprintf(stderr, "FAIL TEST20 pending gap after discontinuity\n");
                    failures++;
                    break;
                }
            }
            printf("TEST20 57ms gap (observation) %s: windows=%u completed_fields=%u\n",
                   predict ? "GAP-AWARE" : "RESET", windows, d.frames_completed);
        }
        /* Within a field, short known gaps retain placement. A hint must
         * never be carried forward to a later discontinuity. */
        fm_cvbs_init(&d, 15360000u, 1);
        fm_cvbs_set_std(&d, CVBS_STD_PAL);
        fm_cvbs_push_i16(&d, iq, win, 1);
        uint32_t skipped = 983;
        fm_cvbs_set_gap(&d, skipped);
        fm_cvbs_push_i16(&d, iq + 2u * (win + skipped), win, 3);
        if (d.line_unplaced || d.vsync_armed || d.gap_missing_samples || d.cur_line < 120) {
            fprintf(stderr, "FAIL TEST20 short known gap lost placement\n");
            failures++;
        }
        fm_cvbs_set_gap(&d, skipped);
        fm_cvbs_push_i16(&d, iq + 2u * (2 * win + skipped), win, 4);
        if (d.gap_missing_samples) {
            fprintf(stderr, "FAIL TEST20 stale gap hint\n");
            failures++;
        }

        /* Reuse the sparse recording up to 732 ms, then restore the full
         * sample stream. Pulses at 740 and 760 ms bound a clean PAL field.
         * Stop just past the second pulse so no next-field pixels leak in. */
        for (int predict = 0; predict < 2; ++predict) {
            fm_cvbs_init(&d, 15360000u, 1);
            fm_cvbs_set_std(&d, CVBS_STD_PAL);
            uint32_t off = 0;
            for (uint32_t k = 0; k < 12; ++k, off += win + gap) {
                if (k && predict) fm_cvbs_set_gap(&d, gap);
                fm_cvbs_push_i16(&d, iq + 2u * off, win, 1 + 2*k);
            }
            uint64_t before = d.sample_pos;
            if (predict) fm_cvbs_set_gap(&d, gap);
            const uint32_t ms = 15360;
            fm_cvbs_push_i16(&d, iq + 2u * off, 10 * ms, 25);
            uint32_t early = d.synced_fields;
            uint64_t first = d.last_vsync_pos;
            off += 10 * ms;
            fm_cvbs_push_i16(&d, iq + 2u * off, 19 * ms, 26);
            uint64_t elapsed = d.last_vsync_pos - before;
            double psnr = compute_luma_psnr_h(ref_gap, d.fb, 288);
            printf("TEST21 PAL resume %s: early=%u synced=%u relock=%.3f ms psnr=%.2f dB\n",
                   predict ? "known" : "unknown", early, d.synced_fields,
                   (double)elapsed / ms, psnr);
            if (early || d.synced_fields != 1 || first < before + 8 * ms ||
                first >= before + 9 * ms || elapsed < 28 * ms || elapsed >= 29 * ms ||
                d.vsync_gap_samples < 20 * ms - 128 || d.vsync_gap_samples > 20 * ms + 128 ||
                d.sample_pos != before + 29 * ms || psnr < 20.0) {
                fprintf(stderr, "FAIL TEST21 resuming after sparse PAL\n");
                failures++;
            }
        }
        failures += check_resume_phases(iq, nsamp, ref_gap, CVBS_STD_PAL, 15360000u);
        free(iq);

        /* Repeat at the BW3 luma rate with TEST3's narrower deviation.
         * Generate these last to preserve the earlier seeded noise vectors. */
        iq = synthesize_ntsc_fm_iq_opt(ref_img, 7680000u, 4, 22.0f, 90000.0f,
                                       2500000.0f, 1, 1.0f, 1, &nsamp);
        failures += check_resume_phases(iq, nsamp, ref_img, CVBS_STD_NTSC, 7680000u);
        free(iq);
        iq = synthesize_pal_fm_iq(ref_gap, 7680000u, 4, 22.0f, 90000.0f,
                                  2500000.0f, 1, &nsamp);
        failures += check_resume_phases(iq, nsamp, ref_gap, CVBS_STD_PAL, 7680000u);
        free(iq);

        failures += check_auto_resume(ref_img, 0, 7680000u);
        failures += check_auto_resume(ref_gap, 1, 7680000u);
        failures += check_auto_resume(ref_img, 0, 15360000u);
        failures += check_auto_resume(ref_gap, 1, 15360000u);
    }

    if (ppm_out) {
        save_quad_ppm(ppm_out, ref_img, out_25db, out_10db, out_768m);
        printf("Wrote 4-panel visual verification PPM: %s\n", ppm_out);
    }

    if (failures == 0) {
        printf("fm_cvbs_demod host test: ALL PASS\n");
        return 0;
    }
    return 1;
}
