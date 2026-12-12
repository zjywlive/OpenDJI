/*
 * fm_cvbs_demod.c — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Self-contained C99 implementation (no libm dependency in the hot path — uses
 * fast rational atan2 and small lookup tables so it compiles both on host and
 * into freestanding -nostdlib aarch64 E3T binaries like s2_sdr_daemon).
 */

#include "fm_cvbs_demod.h"
#include <stddef.h>

#define PI_F          3.14159265358979323846f
#define TWO_PI_F      6.28318530717958647692f
#define INV_TWO_PI_F  0.15915494309189533577f
#define HALF_PI_F     1.57079632679489661923f

/* Reciprocal estimate + two Newton steps.  AArch64 seeds with the single
 * FRECPE instruction; other targets use a bit-hack seed.  fast_atan2f only
 * calls it with mn <= mx, so x is in [1e-12, 1] and the result in [0, 1].
 * This replaces the hardware divide in the per-sample FM discriminator. */
static inline float fast_recip(float x)
{
    float y;
#if defined(__aarch64__)
    __asm__("frecpe %s0, %s1" : "=w"(y) : "w"(x));
#else
    union { float f; uint32_t i; } u;
    u.f = x;
    u.i = 0x7EF311C3u - u.i;
    y = u.f;
#endif
    y = y * (2.0f - x * y);
    y = y * (2.0f - x * y);
    return y;
}

/* Fast rational atan2 approximation: max error < 0.004 rad, zero libm calls */
static inline float fast_atan2f(float y, float x)
{
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    float mn = ax < ay ? ax : ay;
    float mx = ax > ay ? ax : ay;
    if (mx < 1e-12f) return 0.0f;
    float a = mn * fast_recip(mx);
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = HALF_PI_F - r;
    if (x < 0.0f) r = PI_F - r;
    if (y < 0.0f) r = -r;
    return r;
}

/* O(1) fast sin/cos approximation via Bhaskara/parabolic polynomial for chroma LO */
static inline float fast_sinf(float x)
{
    /* O(1) wrap to [-pi, pi] */
    float k = (float)(int)(x * INV_TWO_PI_F + (x >= 0.0f ? 0.5f : -0.5f));
    x -= k * TWO_PI_F;
    const float B = 4.0f / PI_F;
    const float C = -4.0f / (PI_F * PI_F);
    float y = B * x + C * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x)
{
    return fast_sinf(x + HALF_PI_F);
}

/* Fast log10 for telemetry (no libm): exponent + atanh series on the mantissa.
 * Max error ~1e-4 over normal positive floats. */
static inline float fast_log10f(float x)
{
    if (x <= 0.0f) return -99.0f;
    union { float f; uint32_t i; } u = { x };
    int e = (int)((u.i >> 23) & 0xffu) - 127;
    u.i = (u.i & 0x007fffffu) | 0x3f800000u;   /* mantissa in [1,2) */
    float m = u.f;
    float t = (m - 1.0f) / (m + 1.0f);
    float t2 = t * t;
    float ln = 2.0f * t * (1.0f + t2 * (1.0f / 3.0f + t2 * (1.0f / 5.0f + t2 * (1.0f / 7.0f))));
    return (float)e * 0.30102999566f + ln * 0.43429448190f;
}

/* Progressive chroma stage from the smoothed SNR, with hysteresis: improving a
 * stage needs +2 dB, degrading happens at the threshold. */
static int chroma_stage_for(float snr, int cur)
{
    const float thr[3] = { 20.0f, 15.0f, 10.0f };
    int want = 3;
    for (int i = 0; i < 3; i++) {
        float t = thr[i] + ((i < cur) ? 2.0f : 0.0f);
        if (snr >= t) { want = i; break; }
    }
    return want;
}

static inline int clamp_u8(float v)
{
    int iv = (int)(v + 0.5f);
    if (iv < 0) return 0;
    if (iv > 255) return 255;
    return iv;
}

/* Refresh everything that only depends on the sample rate and the detected
 * standard.  Called from fm_cvbs_init() and whenever auto-detect flips NTSC/PAL.
 * The per-pixel subcarrier LO table is the expensive part (640 pixels), so it is
 * built here instead of inside the 9.2 Mpx/s scanline loop. */
static void fm_cvbs_apply_std(fm_cvbs_demod_t *d)
{
    const int   is_pal = (d->detected_std == CVBS_STD_PAL);
    const float fs     = (float)d->sample_rate_hz;
    const float us     = fs * 1e-6f;

    d->us_to_s = us;
    d->bp_s0 = (int)(5.0f * us);
    d->bp_s1 = (int)(8.8f * us);
    d->st_s0 = (int)(0.8f * us);
    d->st_s1 = (int)(3.9f * us);
    d->cb0   = (int)(5.3f * us);
    d->cb1   = (int)(7.8f * us);

    d->first_active = is_pal ? 24 : 20;  /* PAL fields are 312.5H: +1 VBI edge */
    d->act_start = (is_pal ? 10.6f : 9.75f) * us;
    d->step      = ((is_pal ? 52.0f : 52.4f) * us) / (float)CVBS_OUT_W;

    const float fsc = is_pal ? 4433618.75f : 3579545.45f;
    d->w_sc      = TWO_PI_F * fsc / fs;
    d->sc_half_f = 0.5f * fs / fsc;
    d->sc_margin = (int)d->sc_half_f + 2;

    float fpos_last = d->act_start;
    for (int x = 0; x < CVBS_OUT_W; x++) {
        const float fpos = d->act_start + (float)x * d->step;
        const float ph = d->w_sc * fpos;
        d->lo_cos[x] = fast_cosf(ph);
        d->lo_sin[x] = fast_sinf(ph);

        const int idx = (int)fpos;
        d->px_idx[x] = idx;
        d->px_frac[x] = fpos - (float)idx;

        const float fp = fpos - d->sc_half_f;
        const int ip = (int)fp;
        d->px_ip[x] = ip;
        d->px_fpf[x] = fp - (float)ip;

        const float fn = fpos + d->sc_half_f;
        const int in_ = (int)fn;
        d->px_in[x] = in_;
        d->px_fnf[x] = fn - (float)in_;
        fpos_last = fpos;
    }
    d->px_min_len = (int)fpos_last + d->sc_margin + 2;
    d->px_lo_ok = (d->act_start >= (float)d->sc_margin);

    d->min_hsync_s  = (int)(fs * 2.0e-6f);
    d->resync_run_s = (int)(fs * 3.5e-6f);
    d->vsync_s      = (int)(fs * 13.5e-6f);
    d->line_limit   = d->nom_line_samples * 1.06f;
}

void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color)
{
    uint8_t *p = (uint8_t *)d;
    for (uint32_t i = 0; i < sizeof(*d); i++) p[i] = 0;

    if (sample_rate_hz == 0) sample_rate_hz = 15360000u;
    d->sample_rate_hz = sample_rate_hz;
    d->enable_color   = enable_color;
    d->force_std      = CVBS_STD_AUTO;
    d->detected_std   = CVBS_STD_NTSC;
    d->out_h          = 240;

    /* Nominal NTSC line period = 63.5555 us */
    d->nom_line_samples = (float)sample_rate_hz / 15734.2657f;

    /* 1-pole baseband LPF around ~5.5 MHz (or 0.38 * fs for lower rates) */
    float fc = (float)sample_rate_hz * 0.36f;
    if (fc > 5600000.0f) fc = 5600000.0f;
    float rc = 1.0f / (TWO_PI_F * fc);
    float dt = 1.0f / (float)sample_rate_hz;
    d->lpf_alpha = dt / (rc + dt);

    /* Dedicated ~450 kHz LM1881-style sync-separator LPF (crushes FM noise clicks!) */
    float rc_s = 1.0f / (TWO_PI_F * 450000.0f);
    d->sync_lpf_alpha = dt / (rc_s + dt);

    d->sync_level  = -1.0f;
    d->white_level =  1.0f;
    d->level_init  =  0.0f;
    d->line_pos    =  0.0f;
    d->cur_line    =  0;

    d->burst_cos    = 1.0f;
    d->burst_sin    = 0.0f;
    d->chroma_gain  = 2.45f;
    d->field_len_hint = 0;

    fm_cvbs_apply_std(d);
}

/* Select NTSC/PAL by hand, or return to auto-detect (CVBS_STD_AUTO).
 * Forcing a standard sets the line geometry and rebuilds the chroma LO table
 * immediately; AUTO keeps the current detection and lets the next V-sync decide.
 * Safe to call before or after fm_cvbs_init(). */
void fm_cvbs_set_std(fm_cvbs_demod_t *d, cvbs_std_t std)
{
    if (std != CVBS_STD_NTSC && std != CVBS_STD_PAL) std = CVBS_STD_AUTO;
    d->force_std = std;
    if (std == CVBS_STD_AUTO) return;

    const uint32_t fs = d->sample_rate_hz ? d->sample_rate_hz : 15360000u;
    d->detected_std = std;
    d->nom_line_samples = (float)fs /
                          (std == CVBS_STD_PAL ? 15625.0f : 15734.2657f);
    d->out_h = (std == CVBS_STD_PAL) ? 288 : 240;
    fm_cvbs_apply_std(d);
}

void fm_cvbs_set_gap(fm_cvbs_demod_t *d, uint32_t missing_samples)
{
    d->gap_missing_samples = missing_samples;
}

/* A known short gap can still be placed within the current field. Never
 * carry line counts or sync timing across an unobserved field boundary. */
static void fm_cvbs_gap(fm_cvbs_demod_t *d)
{
    uint32_t missing = d->gap_missing_samples;
    int field_len = d->detected_std == CVBS_STD_PAL ? 312 : 262;
    float nls = d->nom_line_samples;
    uint32_t lines = nls > 1.0f ? (uint32_t)((float)missing / nls + 0.5f) : 0;
    int placed = missing && nls > 1.0f && !d->line_unplaced && !d->vsync_armed &&
                 d->cur_line < field_len && lines < (uint32_t)(field_len - d->cur_line);
    fm_cvbs_reset_line(d);
    d->last_hsync_pos = d->last_vsync_pos = 0;
    d->vsync_gap_samples = 0;
    if (placed) {
        d->line_unplaced = 0;
        d->cur_line += (int)lines;
        d->vsync_cooldown -= (int)lines;
        if (d->vsync_cooldown < 0) d->vsync_cooldown = 0;
        return;
    }
    d->vsync_armed = 1;
    d->cur_line = d->vsync_cooldown = 0;
    d->field_start_hsync = d->hsync_count;
    d->hsync_locked = d->missed_hsync = 0;
    d->sync_thr_locked = 0.0f;
    d->chroma_hist = d->color_locked = d->colour_hold = 0;
    for (int i = 0; i < CVBS_OUT_H_MAX; ++i) d->row_written[i] = 0;
}

void fm_cvbs_reset_line(fm_cvbs_demod_t *d)
{
    /* Samples were dropped between capture windows: the line counter no longer tells
     * where we are inside the field, and the daemon sleeps between captures, so a
     * staged line from the previous window is not adjacent to this window's V-sync.
     * Drop the staged tail and re-lock on the next H-sync edge. */
    d->stage_n       = 0;
    d->stage_lost    = 0;
    d->line_unplaced = 1;
    d->resync        = 1;
    d->in_sync       = 0;
    d->sync_run      = 0;
    d->sync_int      = 0.0f;
    d->line_len      = 0;
    d->line_pos      = 0.0f;
    d->prev_i        = 0;
    d->prev_q        = 0;
}

/* Colour killer: a burst is accepted when its power clears both an absolute floor
 * and a multiple of the measured back-porch noise.  A real radio chain can deliver a
 * burst well below the nominal 40 IRE level, so the gate is relative, not fixed. */
#define CK_MIN_AMP2    0.0012f   /* absolute floor, amp^2 (100 IRE = 1.0) */
#define CK_MAX_AMP2    0.16f     /* reject broadband back-porch FM spikes */
#define CK_SNR_K       3.0f      /* burst power must exceed K x the correlated noise power */
#define CK_HYST        0.35f     /* easier to stay locked than to lock */
#define CK_GAIN_MIN    1.0f
#define CK_GAIN_MAX    8.0f      /* restores saturation when the chain attenuates burst */
#define CK_HOLD        4         /* good lines kept as grace after a bad one */
#define BURST_NOM_AMP  0.143f    /* 40 IRE burst amplitude, normalised */

static void fill_black(uint32_t *dst)
{
    for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
}

/* Place the staged lines backwards from a V-sync that just arrived. */
static __attribute__((noinline)) void place_staged(fm_cvbs_demod_t *d)
{
    const int is_pal      = (d->detected_std == CVBS_STD_PAL);
    const int first_active = d->first_active;
    const int active_h     = is_pal ? 288 : 240;

    int n = d->stage_n;
    if (n <= 0 || d->stage_lost) {
        d->stage_n = 0;
        d->stage_lost = 0;
        d->line_unplaced = 0;
        return;
    }

    int flen = d->field_len_hint;
    if (flen < 200 || flen > 350) flen = is_pal ? 312 : 262;

    /* Oldest staged line sits at field line (flen - n). */
    int base  = flen - n - first_active;
    int first = (d->stage_head - n + CVBS_STAGE_LINES) % CVBS_STAGE_LINES;
    for (int k = 0; k < n; k++) {
        int y = base + k;
        if (y < 0 || y >= active_h) continue;
        const uint32_t *src = &d->stage[((first + k) % CVBS_STAGE_LINES) * CVBS_OUT_W];
        uint32_t *dst = &d->fb[y * CVBS_OUT_W];
        for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = src[x];
        d->row_written[y] = 1;
    }
    d->stage_n = 0;
    d->stage_lost = 0;
    d->line_unplaced = 0;
}

/* Rebuild rows that the field never produced (a lost window, or a line too short to
 * decode) from the nearest written rows above and below.  Rows with no neighbour at
 * all keep the previous field's content. */
static __attribute__((noinline)) void interpolate_missing(fm_cvbs_demod_t *d)
{
    const int h = d->out_h > 0 ? d->out_h : 240;
    int y = 0;
    while (y < h) {
        if (d->row_written[y]) { y++; continue; }
        int y0 = y;
        while (y < h && !d->row_written[y]) y++;
        int y1 = y;
        /* Only smooth short dropouts.  A long run is better left holding the previous
         * field's rows than smeared between two distant neighbours. */
        if (y1 - y0 > 4) continue;
        const uint32_t *above = (y0 > 0) ? &d->fb[(y0 - 1) * CVBS_OUT_W] : 0;
        const uint32_t *below = (y1 < h) ? &d->fb[y1 * CVBS_OUT_W] : 0;
        if (!above && !below) return;   /* nothing written this field at all */
        for (int r = y0; r < y1; r++) {
            uint32_t *dst = &d->fb[r * CVBS_OUT_W];
            if (above && below) {
                int a = r - (y0 - 1);       /* distance below the upper row */
                int b = y1 - r;             /* distance above the lower row */
                int ws = a + b;
                for (int x = 0; x < CVBS_OUT_W; x++) {
                    uint32_t ca = above[x], cb = below[x];
                    int rr = (((ca >> 16) & 0xff) * b + ((cb >> 16) & 0xff) * a) / ws;
                    int gg = (((ca >>  8) & 0xff) * b + ((cb >>  8) & 0xff) * a) / ws;
                    int bb = ((ca & 0xff) * b + (cb & 0xff) * a) / ws;
                    dst[x] = 0xff000000u | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bb;
                }
            } else if (above) {
                for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = above[x];
            } else {
                for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = below[x];
            }
            d->interp_rows++;
        }
    }
}

/* Render one completed scanline from d->line_buf[0 .. d->line_len-1] into d->fb */
static __attribute__((noinline)) void decode_scanline(fm_cvbs_demod_t *d)
{
    if (d->vsync_armed) return;
    const int is_pal = (d->detected_std == CVBS_STD_PAL);
    const int first_active = d->first_active;
    const int active_h     = is_pal ? 288 : 240;
    d->out_h = active_h;
    /* PAL parity alternates every line even when the burst is rejected; the burst
     * resynchronises it below. */
    if (is_pal) d->pal_odd ^= 1;

    int y = d->cur_line - first_active + d->relock_row_offset;
    uint32_t *dst;
    if (d->line_unplaced) {
        /* No known row yet: stage the line; place_staged() addresses it at the next V-sync. */
        int slot = d->stage_head;
        dst = &d->stage[slot * CVBS_OUT_W];
        d->stage_head = (slot + 1) % CVBS_STAGE_LINES;
        if (d->stage_n < CVBS_STAGE_LINES) d->stage_n++;
        else d->stage_lost = 1;
        y = -1;
    } else {
        if (y < 0 || y >= active_h) return;
        dst = &d->fb[y * CVBS_OUT_W];
    }
    if (d->line_len < 64) {
        /* Too short to decode.  While unplaced it must still occupy a ring slot so the
         * rest stay aligned; once placed, leave the row alone and let
         * interpolate_missing() rebuild it from its neighbours at field end. */
        if (d->line_unplaced) fill_black(dst);
        return;
    }

    const float fs = (float)d->sample_rate_hz;
    const float us_to_s = d->us_to_s;

    /* Standard video line geometry (measured from H-sync falling edge = 0 us),
     * precomputed in fm_cvbs_apply_std():
     *   Sync tip:    0.0 ..  4.7 us
     *   Back porch:  4.7 ..  9.4 us  (color burst ~5.3 .. 7.8 us)
     *   Active video: 9.4 .. 62.0 us (NTSC, 52.6 us) / 10.5 .. 62.5 us (PAL, 52.0 us)
     */
    int bp_s0 = d->bp_s0;
    int bp_s1 = d->bp_s1;
    int st_s0 = d->st_s0;
    int st_s1 = d->st_s1;
    if (bp_s1 >= d->line_len) bp_s1 = d->line_len - 1;
    if (st_s1 >= d->line_len) st_s1 = d->line_len - 1;

    /* Per-line DC clamping using this line's sync-tip and back-porch averages */
    float sync_avg = 0.0f;
    int sync_n = 0;
    for (int i = st_s0; i < st_s1; i++) { sync_avg += d->line_buf[i]; sync_n++; }
    if (sync_n > 0) sync_avg /= (float)sync_n;
    else sync_avg = d->sync_level;

    float blank_avg = 0.0f;
    int blank_n = 0;
    for (int i = bp_s0; i < bp_s1; i++) { blank_avg += d->line_buf[i]; blank_n++; }
    if (blank_n > 0) blank_avg /= (float)blank_n;
    else blank_avg = sync_avg + 0.286f * (d->white_level - d->sync_level);

    /* Vertical-interval line (equalising or broad pulse): sync is low again at
     * ~32.3..33.5 us where a normal line carries picture.  Draw it black instead of
     * a torn row.  A black picture sits at blanking level, so only a real pulse
     * reaches this threshold. */
    {
        int w0 = (int)(32.3f * us_to_s);
        int w1 = (int)(33.5f * us_to_s);
        if (w1 > w0 && w1 < d->line_len) {
            float m = 0.0f;
            for (int i = w0; i < w1; i++) m += d->line_buf[i];
            m /= (float)(w1 - w0);
            if ((blank_avg - sync_avg) > 0.05f &&
                m < sync_avg + 0.4f * (blank_avg - sync_avg)) {
                fill_black(dst);
                if (!d->line_unplaced) d->row_written[y] = 1;
                d->vbi_blanked++;
                return;
            }
        }
    }

    /* Sync pulse height = 0.2857 of full composite swing (40 IRE / 140 IRE).
     * Blend per-line sync height with global envelope for noise immunity. */
    float line_sync_h = blank_avg - sync_avg;
    float glob_span   = d->white_level - d->sync_level;
    if (glob_span < 0.05f) glob_span = 0.05f;
    float video_span = glob_span * 0.7143f;
    if (line_sync_h > glob_span * 0.14f && line_sync_h < glob_span * 0.45f) {
        /* 40 IRE sync -> 100 IRE white = 2.5 * sync_h */
        video_span = 0.65f * (line_sync_h * 2.5f) + 0.35f * video_span;
        /* Anchor sync_thr_locked at exact 50% sync-to-blanking midpoint (20 IRE, bright-scene invariant) */
        if (d->hsync_locked) {
            float mid = 0.5f * (sync_avg + blank_avg);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f) ? mid : (0.75f * d->sync_thr_locked + 0.25f * mid);
        }
    }
    if (video_span < 0.04f) video_span = 0.04f;
    float inv_video_span = 1.0f / video_span;

    /* Optional quadrature color burst phase lock (requires fs >= 10 MSPS) */
    int use_chroma = 0;
    float burst_cos = d->burst_cos, burst_sin = d->burst_sin;
    float chroma_gain = d->chroma_gain;
    const float w_sc = d->w_sc;

    if (d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = d->cb0;
        int cb1 = d->cb1;
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        float acc_c = 0.0f, acc_s = 0.0f, acc_2 = 0.0f;
        int cn = 0;
        for (int i = cb0; i < cb1; i++) {
            float v = (d->line_buf[i] - blank_avg) * inv_video_span;
            float ph = w_sc * (float)i;
            acc_c += v * fast_cosf(ph);
            acc_s += v * fast_sinf(ph);
            acc_2 += v * v;
            cn++;
        }
        if (cn > 8) {
            acc_c = (2.0f * acc_c) / (float)cn;
            acc_s = (2.0f * acc_s) / (float)cn;
            float amp2 = acc_c * acc_c + acc_s * acc_s;
            d->last_burst_amp = amp2;

            /* Noise power in the burst band: what the burst window holds minus the
             * fitted sinusoid.  Measured in the same window, so it does not depend on
             * where the porch edges land and it tracks the phase-estimate noise. */
            float total = acc_2 / (float)cn;
            float noise_p = total - 0.5f * amp2;
            if (noise_p < 0.0f) noise_p = 0.0f;
            d->colour_noise = (d->colour_noise <= 0.0f) ? noise_p
                                                        : (0.85f * d->colour_noise + 0.15f * noise_p);
            float n2 = d->colour_noise;

            /* Real SNR estimate for telemetry and the progressive chroma stage:
             * burst power against the noise power in the same window (the same
             * units the gate uses).  Smoothed so the number is usable on air. */
            if (noise_p > 1e-9f) {
                float snr_lin = amp2 * (float)cn / (4.0f * noise_p);
                if (snr_lin < 1.0f) snr_lin = 1.0f;
                float snr_db = 10.0f * fast_log10f(snr_lin);
                d->est_snr_db = (d->est_snr_db == 0.0f)
                                    ? snr_db
                                    : (0.9f * d->est_snr_db + 0.1f * snr_db);
            }

            /* Gate on burst power against the measured noise, with hysteresis.
             * The burst estimate averages cn samples, so its noise power is
             * ~4 * noise / cn (two quadrature components), not noise itself. */
            float gate = CK_MIN_AMP2;
            float snr_gate = CK_SNR_K * 4.0f * n2 / (float)cn;
            if (snr_gate > gate) gate = snr_gate;
            if (d->colour_hold > 0) gate *= CK_HYST;

            int ok = (amp2 > gate && amp2 < CK_MAX_AMP2);
            if (ok) {
                float r = amp2;
                for (int k = 0; k < 5; k++) r = 0.5f * (r + amp2 / (r + 1e-9f));
                float inv_amp = 1.0f / (r + 1e-6f);
                /* NTSC color burst is at 180 deg (-U axis), so reference cos/sin = (-acc_c, -acc_s)/amp */
                float bc = -acc_c * inv_amp;
                float bs = -acc_s * inv_amp;
                if (is_pal) {
                    /* PAL swings the burst +-45 deg per line.  Rotate it back to the
                     * unswung axis and remember which lines carry inverted V. */
                    int odd = (bs < 0.0f) ? 1 : 0;
                    const float c45 = 0.70710678f;
                    float rs = odd ? -c45 : c45;   /* sin of the rotation: +45 odd, -45 even */
                    float nb = bc * c45 - bs * rs;
                    float ns = bc * rs + bs * c45;
                    bc = nb;
                    bs = ns;
                    d->pal_odd = odd ? 0 : 1;
                }
                d->burst_cos = bc;
                d->burst_sin = bs;
                /* Compensate a burst attenuated by the radio chain (clamped). */
                chroma_gain = 2.45f * BURST_NOM_AMP * inv_amp;
                if (chroma_gain < CK_GAIN_MIN) chroma_gain = CK_GAIN_MIN;
                if (chroma_gain > CK_GAIN_MAX) chroma_gain = CK_GAIN_MAX;
                d->chroma_gain = chroma_gain;
                if (d->colour_hold < CK_HOLD) d->colour_hold++;
            } else if (d->colour_hold > 0) {
                d->colour_hold--;
            }

            if (ok || d->colour_hold > 0) {
                burst_cos = d->burst_cos;
                burst_sin = d->burst_sin;
                chroma_gain = d->chroma_gain;
                use_chroma = 1;
                d->color_locked = 1;
            } else {
                d->color_locked = 0;
            }
        }
    }

    const float act_start = d->act_start;
    const float step      = d->step;

    /* Exact fractional half-subcarrier-cycle offset for clean zero-dot-crawl comb notch */
    const float sc_half_f = d->sc_half_f;
    const int   sc_margin = d->sc_margin;

    uint32_t *row = dst;

    /* Simple boxcar chroma LPF over 1 subcarrier cycle + LPF rolloff gain comp (1.22x) */
    float u_filt = 0.0f, v_filt = 0.0f;

    /* A full-length line uses the precomputed pixel grid; a short one falls back
     * to the clamped scalar path (rare, already-degraded lines only). */
    const int fast = d->px_lo_ok && (d->line_len >= d->px_min_len);
    const float *lb = d->line_buf;
    /* First colour line after a mono stretch has no history: use full chroma. */
    const int stage = (use_chroma && d->chroma_hist) ? d->chroma_stage : 0;
    const int slot  = d->chroma_hist_idx;
    /* Keep the high-SNR path free: only maintain the vertical history when a
     * reduced-bandwidth stage is active (or about to become active). */
    const int store_hist = (stage > 0 || d->chroma_stage > 0);

    /* Luma-only path: no chroma IIR and no vertical history, so the per-pixel
     * work is independent and the compiler can vectorise it.  Used whenever
     * colour is off or the progressive stage has reached mono. */
    if (!(use_chroma && stage < 3)) {
        if (fast) {
            for (int x = 0; x < CVBS_OUT_W; x++) {
                int idx = d->px_idx[x];  float frac = d->px_frac[x];
                int ip  = d->px_ip[x];   float fpf  = d->px_fpf[x];
                int in_ = d->px_in[x];   float fnf  = d->px_fnf[x];
                float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);
                float comp = (raw - blank_avg) * inv_video_span;
                float rp = lb[ip] + fpf * (lb[ip + 1] - lb[ip]);
                float rn = lb[in_] + fnf * (lb[in_ + 1] - lb[in_]);
                float s_prev = (rp - blank_avg) * inv_video_span;
                float s_next = (rn - blank_avg) * inv_video_span;
                float y_val  = 0.5f * comp + 0.25f * (s_prev + s_next);
                uint32_t g8 = (uint32_t)clamp_u8(y_val * 255.0f);
                row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
            }
        } else {
            for (int x = 0; x < CVBS_OUT_W; x++) {
                float fpos = act_start + (float)x * step;
                if (fpos < (float)sc_margin) fpos = (float)sc_margin;
                if (fpos > (float)(d->line_len - sc_margin - 2))
                    fpos = (float)(d->line_len - sc_margin - 2);
                int idx = (int)fpos; float frac = fpos - (float)idx;
                float fp = fpos - sc_half_f; int ip = (int)fp; float fpf = fp - (float)ip;
                float fn = fpos + sc_half_f; int in_ = (int)fn; float fnf = fn - (float)in_;
                float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);
                float comp = (raw - blank_avg) * inv_video_span;
                float rp = lb[ip] + fpf * (lb[ip + 1] - lb[ip]);
                float rn = lb[in_] + fnf * (lb[in_ + 1] - lb[in_]);
                float s_prev = (rp - blank_avg) * inv_video_span;
                float s_next = (rn - blank_avg) * inv_video_span;
                float y_val  = 0.5f * comp + 0.25f * (s_prev + s_next);
                uint32_t g8 = (uint32_t)clamp_u8(y_val * 255.0f);
                row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
            }
        }
        d->chroma_hist = 0;
        d->chroma_stage = chroma_stage_for(d->est_snr_db, d->chroma_stage);
        if (!d->line_unplaced) d->row_written[y] = 1;
        return;
    }

    for (int x = 0; x < CVBS_OUT_W; x++) {
        int idx, ip, in_;
        float frac, fpf, fnf;
        float fpos = 0.0f;

        if (fast) {
            idx  = d->px_idx[x];  frac = d->px_frac[x];
            ip   = d->px_ip[x];   fpf  = d->px_fpf[x];
            in_  = d->px_in[x];   fnf  = d->px_fnf[x];
        } else {
            fpos = act_start + (float)x * step;
            if (fpos < (float)sc_margin) fpos = (float)sc_margin;
            if (fpos > (float)(d->line_len - sc_margin - 2))
                fpos = (float)(d->line_len - sc_margin - 2);
            idx = (int)fpos; frac = fpos - (float)idx;
            float fp = fpos - sc_half_f; ip = (int)fp; fpf = fp - (float)ip;
            float fn = fpos + sc_half_f; in_ = (int)fn; fnf = fn - (float)in_;
        }

        float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);
        float comp = (raw - blank_avg) * inv_video_span;

        /* Fractional +/- half-cycle interpolation completely cancels subcarrier dot-crawl */
        float rp = lb[ip] + fpf * (lb[ip + 1] - lb[ip]);
        float rn = lb[in_] + fnf * (lb[in_ + 1] - lb[in_]);

        float s_prev = (rp - blank_avg) * inv_video_span;
        float s_next = (rn - blank_avg) * inv_video_span;
        float y_val  = 0.5f * comp + 0.25f * (s_prev + s_next);

        if (use_chroma && stage < 3) {
            float c_sig  = comp - y_val;

            /* Precomputed LO on a full line; a clamped line recomputes it. */
            float c_lo, s_lo;
            if (fast) {
                c_lo = d->lo_cos[x];
                s_lo = d->lo_sin[x];
            } else {
                float ph = w_sc * fpos;
                c_lo = fast_cosf(ph);
                s_lo = fast_sinf(ph);
            }
            /* Rotate by burst phase: cos(ph - phi_b) = c_lo*bc + s_lo*bs */
            float ref_u = c_lo * burst_cos + s_lo * burst_sin;
            float ref_v = s_lo * burst_cos - c_lo * burst_sin;
            if (is_pal && d->pal_odd) ref_v = -ref_v;   /* PAL: V inverted on these lines */

            float u_inst = chroma_gain * c_sig * ref_u;
            float v_inst = -chroma_gain * c_sig * ref_v;
            /* Low-pass chroma (~1.2 MHz) */
            u_filt = 0.70f * u_filt + 0.30f * u_inst;
            v_filt = 0.70f * v_filt + 0.30f * v_inst;

            /* Progressive chroma: average U/V over 2 or 4 lines as the SNR
             * drops.  Keeps colour longer and removes chroma noise smoothly. */
            float u_out = u_filt, v_out = v_filt;
            if (stage == 1) {
                u_out = 0.5f * (u_filt + d->u_hist[(slot + 3) & 3][x]);
                v_out = 0.5f * (v_filt + d->v_hist[(slot + 3) & 3][x]);
            } else if (stage == 2) {
                u_out = 0.25f * (u_filt + d->u_hist[(slot + 3) & 3][x] +
                                 d->u_hist[(slot + 2) & 3][x] + d->u_hist[(slot + 1) & 3][x]);
                v_out = 0.25f * (v_filt + d->v_hist[(slot + 3) & 3][x] +
                                 d->v_hist[(slot + 2) & 3][x] + d->v_hist[(slot + 1) & 3][x]);
            }
            if (store_hist) {
                d->u_hist[slot][x] = u_filt;
                d->v_hist[slot][x] = v_filt;
            }

            /* YUV -> RGB (Rec.601) */
            float r = (y_val + 1.140f * v_out) * 255.0f;
            float g = (y_val - 0.395f * u_out - 0.581f * v_out) * 255.0f;
            float b = (y_val + 2.032f * u_out) * 255.0f;
            row[x] = 0xff000000u |
                     ((uint32_t)clamp_u8(r) << 16) |
                     ((uint32_t)clamp_u8(g) << 8)  |
                     (uint32_t)clamp_u8(b);
        } else {
            uint32_t g8 = (uint32_t)clamp_u8(y_val * 255.0f);
            row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
        }
    }
    if (use_chroma && stage < 3 && store_hist) {
        d->chroma_hist_idx = (slot + 1) & 3;
        d->chroma_hist = 1;
    } else {
        d->chroma_hist = 0;
    }
    d->chroma_stage = chroma_stage_for(d->est_snr_db, d->chroma_stage);
    if (!d->line_unplaced) d->row_written[y] = 1;
}

#ifdef ODJI_FM_CVBS_TEST
void fm_cvbs_decode_line_test(fm_cvbs_demod_t *d)
{
    decode_scanline(d);
}
void fm_cvbs_interp_test(fm_cvbs_demod_t *d)
{
    interpolate_missing(d);
}
#endif

/* Core per-sample baseband processor shared by i16 and i8 inputs.
 * always_inline matters on the device: the freestanding AArch64 build otherwise
 * emits an out-of-line call with a 12-register prologue/epilogue on every one of
 * the 15.36 M samples per second. */
static inline __attribute__((always_inline)) int process_baseband_sample(fm_cvbs_demod_t *d, float bb)
{
    int field_done = 0;
    d->sample_pos++;
    const float fs = (float)d->sample_rate_hz;   /* used only on H/V-sync edges */

    /* 1-pole video LPF (~5.6 MHz) + dedicated LM1881-style sync-separator LPF (~450 kHz) */
    d->lpf_y    += d->lpf_alpha      * (bb - d->lpf_y);
    d->sync_lpf += d->sync_lpf_alpha * (bb - d->sync_lpf);
    float v  = d->lpf_y;
    float vs = d->sync_lpf;

    /* Adaptive envelope tracking on the clean 450 kHz sync_lpf (immune to FM noise
     * clicks!).  AGC and fading move on a ~10 ms scale, so refreshing every 8th
     * sample is still >100x faster than the signal and keeps ~12 float ops out of
     * the other 7 samples.  The slice threshold is held between refreshes. */
    if ((d->env_tick++ & 7u) == 0u) {
        if (d->level_init < 128.0f) {
            if (d->level_init == 0.0f) {
                d->sync_level  = vs;
                d->white_level = vs + 0.2f;
            } else {
                if (vs < d->sync_level)  d->sync_level  = vs;
                if (vs > d->white_level) d->white_level = vs;
            }
            d->level_init += 1.0f;
        } else {
            float ds = vs - d->sync_level;
            if (ds < -0.35f) ds = -0.35f;
            if (vs < d->sync_level)  d->sync_level  += 0.03f * ds;
            else                     d->sync_level  += 0.00003f * ds;

            float dw = vs - d->white_level;
            if (dw > 0.35f) dw = 0.35f;
            if (vs > d->white_level) d->white_level += 0.015f * dw;
            else                     d->white_level += 0.00002f * dw;
        }

        float span = d->white_level - d->sync_level;
        if (span < 0.08f) span = 0.08f;

        /* Sync slice threshold sits halfway between sync-tip (0.0) and blanking
         * (0.286) = 0.145; when locked, prefer the scene-brightness-invariant 50%
         * sync/blanking plateau midpoint. */
        d->sync_thr_cur = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                              ? d->sync_thr_locked
                              : (d->sync_level + 0.145f * span);
    }
    float sync_thr = d->sync_thr_cur;

    /* Store clean video sample into current scanline buffer */
    if (d->line_len < 2048) {
        d->line_buf[d->line_len++] = v;
    }

    /* Rate-derived run lengths are precomputed in fm_cvbs_apply_std(); they used
     * to be recomputed (with two float->int conversions) on every sample. */
    const int min_hsync_s = d->min_hsync_s;   /* >= 2.0 us -> valid H-sync */
    const int resync_run  = d->resync_run_s;  /* after V-sync: real H-sync, not a 2.3 us equalising pulse */
    const int vsync_s     = d->vsync_s;       /* >= 13.5 us -> broad V-sync pulse */

    /* Leaky sync integrator tolerates single-sample FM clicks even at 8-10 dB SNR */
    if (vs < sync_thr) {
        d->sync_int += 1.0f;
        d->sync_run = (int)d->sync_int;
        /* Falling-edge H-sync detection: reject V-sync broad pulses (< 0.55*nom) during initial lock,
         * and tighten to [0.78 .. 1.06]*nom once flywheel PLL is locked */
        if (!d->in_sync && d->sync_run >= (d->resync ? resync_run : min_hsync_s)) {
            d->in_sync = 1;
            int min_phase_ok = d->resync ? 1
                              : (d->hsync_locked ? (d->line_pos > d->nom_line_samples * 0.78f)
                                                 : (d->line_pos > d->nom_line_samples * 0.55f));
            if (min_phase_ok) {
                d->resync = 0;
                /* Trim back to the actual falling edge (sync_run + ~0.35 us sync LPF delay) */
                int lead = d->sync_run + (int)(fs * 0.35e-6f);
                int trim = d->line_len - lead;
                if (trim > 0) d->line_len = trim;
                if (d->hsync_locked) {
                    decode_scanline(d);
                }

                /* Preserve the exact leading sync samples already in line_buf */
                int keep = lead;
                if (keep > 2048) keep = 2048;
                if (trim > 0 && trim + keep <= 2048) {
                    for (int k = 0; k < keep; k++) d->line_buf[k] = d->line_buf[trim + k];
                } else {
                    for (int k = 0; k < keep; k++) d->line_buf[k] = d->sync_level;
                }
                d->line_len = keep;
                d->line_pos = (float)keep;
                if (d->last_hsync_pos != 0u && d->sample_pos > d->last_hsync_pos) {
                    uint64_t gap = d->sample_pos - d->last_hsync_pos;
                    /* Drop a skipped line or a V-sync interval. */
                    if (gap < (uint64_t)(d->nom_line_samples * 1.5f)) {
                        d->line_sum += gap;
                        if (++d->line_n >= 4096u) {
                            d->line_avg_x100 = (uint32_t)((d->line_sum * 100u) / d->line_n);
                            d->line_sum = 0u;
                            d->line_n = 0u;
                        }
                    }
                }
                d->last_hsync_pos = d->sample_pos;
                d->cur_line++;
                d->hsync_count++;
                d->hsync_locked = 1;
                d->missed_hsync = 0;
                if (d->vsync_cooldown > 0) d->vsync_cooldown--;
            }
        }
        /* Broad V-sync pulse detection (>= 13.5 us continuous sync) */
        if (d->sync_run >= vsync_s && d->vsync_cooldown == 0) {
            int acquiring = d->vsync_armed;
            d->vsync_count++;
            if (d->last_vsync_pos != 0u && d->sample_pos > d->last_vsync_pos) {
                uint64_t gap = d->sample_pos - d->last_vsync_pos;
                d->vsync_gap_samples = (gap > 0xffffffffu) ? 0xffffffffu : (uint32_t)gap;
            }
            d->last_vsync_pos = d->sample_pos;
            if (d->vsync_armed) {
                /* A partial field cannot provide geometry or a live frame. */
                d->vsync_armed = 0;
                d->line_unplaced = 0;
                d->cur_line = 0;
            } else if (d->line_unplaced) {
                /* A window boundary left the row unknown: place the staged tail of the
                 * field that just ended, backwards from this V-sync. */
                place_staged(d);
            } else if (d->cur_line > 200 && d->cur_line < 350) {
                d->field_len_hint = d->cur_line;
            }
            /* Rebuild rows this field never produced, then start a fresh map. */
            interpolate_missing(d);
            for (int i = 0; i < CVBS_OUT_H_MAX; i++) d->row_written[i] = 0;
            d->lines_last_field = d->cur_line;
            {
                const float fsf = (float)d->sample_rate_hz;
                const cvbs_std_t was = d->detected_std;
                if (d->force_std != CVBS_STD_AUTO) {
                    /* A forced standard must drive geometry too, not just disable
                     * auto-detect; otherwise a caller that sets force_std after
                     * fm_cvbs_init() decodes PAL with NTSC line rate and LO. */
                    d->detected_std = d->force_std;
                    d->nom_line_samples = (d->force_std == CVBS_STD_PAL)
                                              ? fsf / 15625.0f : fsf / 15734.2657f;
                    d->out_h = (d->force_std == CVBS_STD_PAL) ? 288 : 240;
                } else if (d->cur_line > 200 && d->cur_line < 350) {
                    if (d->cur_line > 285) {
                        d->detected_std = CVBS_STD_PAL;
                        d->nom_line_samples = fsf / 15625.0f;
                        d->out_h = 288;
                    } else {
                        d->detected_std = CVBS_STD_NTSC;
                        d->nom_line_samples = fsf / 15734.2657f;
                        d->out_h = 240;
                    }
                }
                /* Geometry and the chroma LO table are per-standard; refresh only
                 * when the decision actually changes (once per standard switch). */
                if (d->detected_std != was) {
                    fm_cvbs_apply_std(d);
                    /* In a stream the field just measured was drawn with the
                     * old geometry. Use this pulse to start the first field
                     * with the new geometry, including its row correction. */
                    if (d->seq_valid && d->force_std == CVBS_STD_AUTO) {
                        acquiring = 1;
                        if (!d->first_format_change) d->first_format_change = d->sample_pos;
                    }
                }
            }
            if (!acquiring && d->cur_line > 100) {
                d->frames_completed++;
                /* A missing pulse can advance the flywheel. Require observed
                 * line edges on at least half the lines for live video. */
                if (d->hsync_count - d->field_start_hsync >= (uint32_t)d->cur_line / 2u) {
                    d->synced_fields++;
                    if (d->on_synced_field) d->on_synced_field(d->field_context);
                }
                field_done = 1;
            }
            d->field_start_hsync = d->hsync_count;
            d->cur_line = 0;
            d->vsync_cooldown = 180;
            /* The second field of an interlaced source starts half a line later, so its
             * first H-sync lands near half a line in the PLL grid.  Detect that here and
             * let that one edge re-phase; a line-aligned field keeps the strict gate. */
            {
                float vph = d->line_pos / d->nom_line_samples;
                d->resync = (vph > 0.35f && vph < 0.75f) ? 1 : 0;
                /* A half-line rephase counts one extra VBI edge. PAL's
                 * nominal first_active already includes it, NTSC's does
                 * not. Correct only the first field's display coordinates. */
                d->relock_row_offset = acquiring
                    ? (d->detected_std == CVBS_STD_PAL) - d->resync : 0;
            }
        }
    } else {
        d->sync_int -= 2.0f;
        if (d->sync_int <= 0.0f) {
            d->sync_int = 0.0f;
            d->in_sync = 0;
            d->sync_run = 0;
        }
    }

    /* Flywheel free-run if an H-sync pulse was lost in heavy FPV noise */
    d->line_pos += 1.0f;
    if (d->line_pos >= d->line_limit) {
        decode_scanline(d);
        d->line_len = 0;
        d->line_pos -= d->nom_line_samples;
        d->cur_line++;
        d->missed_hsync++;
        if (d->missed_hsync >= 10) {
            d->hsync_locked = 0;
            d->sync_thr_locked = 0.0f;
            d->color_locked = 0;
            d->colour_hold = 0;
        }
        if (d->vsync_cooldown > 0) d->vsync_cooldown--;
        /* Free-run field wrap.  Keep it above both field lengths (262 NTSC, 312 PAL)
         * so the V-sync still sees the real count and auto-detect can tell them apart;
         * the old 263 reset fired before a PAL field could ever reach 285. */
        if (d->cur_line >= 350) {
            d->relock_row_offset = 0;
            if (d->line_unplaced) place_staged(d);
            interpolate_missing(d);
            for (int i = 0; i < CVBS_OUT_H_MAX; i++) d->row_written[i] = 0;
            d->cur_line = 0;
            d->field_start_hsync = d->hsync_count;
            d->frames_completed++;
            field_done = 1;
        }
    }

    return field_done;
}

static inline int32_t subtract_dc(int16_t sample, int32_t dc)
{
    int64_t v = (int64_t)sample - dc;
    return v < INT16_MIN ? INT16_MIN : v > INT16_MAX ? INT16_MAX : (int32_t)v;
}

int fm_cvbs_process_i16_strided(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count,
                                uint32_t stride_i16, int32_t dc_i, int32_t dc_q)
{
    if (stride_i16 < 2u) stride_i16 = 2u;
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        const int16_t *pair = iq + (size_t)n * stride_i16;
        int32_t ci = subtract_dc(pair[0], dc_i);
        int32_t cq = subtract_dc(pair[1], dc_q);
        float cross = (float)(pi * cq - pq * ci);
        /* Two consecutive (-32768, -32768) pairs have dot product 2^31. */
        float dot   = (float)((int64_t)pi * ci + (int64_t)pq * cq);
        pi = ci;
        pq = cq;
        float df = sign * fast_atan2f(cross, dot);
        fields += process_baseband_sample(d, df);
    }
    d->prev_i = pi;
    d->prev_q = pq;
    return fields;
}

int fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count)
{
    return fm_cvbs_process_i16_strided(d, iq, count, 2u, 0, 0);
}

int fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        float cross = (float)(pi * cq - pq * ci);
        float dot   = (float)(pi * ci + pq * cq);
        pi = ci;
        pq = cq;
        float df = sign * fast_atan2f(cross, dot);
        fields += process_baseband_sample(d, df);
    }
    d->prev_i = pi;
    d->prev_q = pq;
    return fields;
}

int fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count)
{
    int fields = 0;
    const float sign = d->invert_fm ? -1.0f : 1.0f;
    const float scale = PI_F / 127.0f;
    for (uint32_t n = 0; n < count; n++)
        fields += process_baseband_sample(d, sign * (float)phase[n] * scale);
    return fields;
}

/* Shared continuity gate for the push_* wrappers. */
static void fm_cvbs_push_gap(fm_cvbs_demod_t *d, uint32_t seq)
{
    if (!d->seq_valid || seq != d->last_seq + 1u) fm_cvbs_gap(d);
    d->gap_missing_samples = 0;
    d->last_seq = seq;
    d->seq_valid = 1;
}

int fm_cvbs_push_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count, uint32_t seq)
{
    return fm_cvbs_push_i16_strided(d, iq, count, 2u, 0, 0, seq);
}

int fm_cvbs_push_i16_strided(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count,
                             uint32_t stride_i16, int32_t dc_i, int32_t dc_q, uint32_t seq)
{
    fm_cvbs_push_gap(d, seq);
    return fm_cvbs_process_i16_strided(d, iq, count, stride_i16, dc_i, dc_q);
}

int fm_cvbs_push_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count, uint32_t seq)
{
    fm_cvbs_push_gap(d, seq);
    return fm_cvbs_process_i8(d, iq, count);
}

int fm_cvbs_push_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count, uint32_t seq)
{
    fm_cvbs_push_gap(d, seq);
    return fm_cvbs_process_phase_i8(d, phase, count);
}

int fm_cvbs_push_phase_stream(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count,
                              uint32_t seq, void (*on_field)(void *), void *context)
{
    void (*saved)(void *) = d->on_synced_field;
    void *saved_context = d->field_context;
    d->on_synced_field = on_field;
    d->field_context = context;
    int fields = fm_cvbs_push_phase_i8(d, phase, count, seq);
    d->on_synced_field = saved;
    d->field_context = saved_context;
    return fields;
}

void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px)
{
    int src_h = d->out_h > 0 ? d->out_h : 240;
    for (int y = 0; y < 360; y++) {
        int sy = (y * src_h) / 360;
        if (sy >= src_h) sy = src_h - 1;
        const uint32_t *src = &d->fb[sy * CVBS_OUT_W];
        uint32_t *dst = &dst_argb[y * dst_stride_px];
        for (int x = 0; x < CVBS_OUT_W; x++) {
            dst[x] = src[x];
        }
    }
}
