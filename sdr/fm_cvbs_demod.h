/*
 * fm_cvbs_demod.h — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Designed for DJI Goggles N3 / G3 internal Sparrow2 SDR I/Q streams
 * (15.36 MSPS @ bw_code=4 or 7.68 MSPS @ bw_code=3, int16 or int8 I/Q)
 * running directly on the E3T ARM64 CPU with zero external dependencies.
 *
 * Pipeline:
 *   1. Amplitude-independent FM discriminator: fast_atan2(I[n-1]*Q[n] - Q[n-1]*I[n],
 *      I[n-1]*I[n] + Q[n-1]*Q[n]) — built-in hard limiter immune to multipath fading.
 *   2. Baseband low-pass + de-emphasis filter (~4.8 MHz @ 15.36 MSPS).
 *   3. Adaptive sync-tip (0 IRE) / peak-white (100 IRE) clamping — immune to
 *      +/-500 kHz LO frequency offset and VTX deviation spread (3-6 MHz).
 *   4. Flywheel H-sync PLL + integrated V-sync broad-pulse detector (auto NTSC/PAL).
 *   5. 640-pixel active line sampler + optional quadrature chroma demodulator
 *      with automatic color-killer under noisy long-range FPV SNR.
 */

#ifndef ODJI_FM_CVBS_DEMOD_H
#define ODJI_FM_CVBS_DEMOD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CVBS_OUT_W      640
#define CVBS_OUT_H_MAX  288   /* 240 active lines NTSC, 288 active lines PAL (single field) */

/* Lines held while the field position is unknown (a capture window may start anywhere
 * inside a field).  One 16 ms N3 window is ~251 NTSC lines and ~250 PAL lines, so 128
 * was too small: any window whose first V-sync arrived late overflowed and discarded
 * the whole batch.  Size for a full PAL field plus margin. */
#define CVBS_STAGE_LINES 352

typedef enum {
    CVBS_STD_AUTO = 0,
    CVBS_STD_NTSC = 1,   /* 525i / 59.94 Hz, 15734.26 Hz H-rate, 3.579545 MHz chroma */
    CVBS_STD_PAL  = 2    /* 625i / 50.00 Hz, 15625.00 Hz H-rate, 4.433619 MHz chroma */
} cvbs_std_t;

typedef struct {
    /* Configuration */
    uint32_t sample_rate_hz;   /* e.g. 15360000 or 7680000 */
    int      enable_color;     /* 1 = quadrature chroma + color killer, 0 = luma only */
    int      invert_fm;        /* 0 = standard FPV (sync = lower freq), 1 = inverted */
    cvbs_std_t force_std;      /* CVBS_STD_AUTO, NTSC, or PAL */

    /* Discriminator state */
    int32_t  prev_i;
    int32_t  prev_q;
    float    lpf_y;
    float    lpf_alpha;
    float    sync_lpf;         /* dedicated ~500 kHz sync-separator LPF (LM1881-style) */
    float    sync_lpf_alpha;
    float    sync_int;         /* leaky sync-pulse width integrator (noise/click immune) */

    /* Adaptive baseband level tracking (in discriminator radians/sample) */
    float    sync_level;       /* tracks 0 IRE sync tip */
    float    white_level;      /* tracks 100 IRE peak white */
    float    level_init;
    float    sync_thr_locked;  /* smoothed 20 IRE sync/blanking midpoint when locked */

    /* Sync detector & flywheel PLL state */
    float    nom_line_samples; /* nominal samples per line (976.21 NTSC / 983.04 PAL @ 15.36M) */
    float    line_pos;         /* sample offset inside current line [0 .. nom_line_samples) */
    int      in_sync;          /* currently below sync threshold */
    int      sync_run;         /* consecutive samples below sync threshold */
    int      hsync_locked;     /* 1 = flywheel PLL locked to H-sync phase, 0 = acquiring */
    int      missed_hsync;     /* consecutive free-run lines without H-sync */
    int      vsync_armed;      /* streaming gap: next real V-sync only establishes phase */
    int      vsync_cooldown;   /* lines until next V-sync allowed */
    int      cur_line;         /* current line index within field */
    int      lines_last_field; /* detected lines in previous field (for NTSC/PAL auto) */
    cvbs_std_t detected_std;

    /* Current line scratch buffer (max 2048 samples @ 30.72 MSPS) */
    float    line_buf[2048];
    int      line_len;

    /* Output framebuffer (ARGB8888, 640 x active_h) */
    uint32_t fb[CVBS_OUT_W * CVBS_OUT_H_MAX];
    int      out_h;            /* 240 for NTSC, 288 for PAL */

    /* Line placement across capture-window boundaries.
     * A window starts mid-field, so lines decoded before its first V-sync cannot be
     * addressed by row yet.  They are staged and placed backwards from that V-sync. */
    int      line_unplaced;    /* 1 = current line has no known row yet */
    int      resync;           /* 1 = accept the next H-sync edge at any phase */
    int      stage_head;       /* next ring slot */
    int      stage_n;          /* staged lines, 0 .. CVBS_STAGE_LINES */
    int      stage_lost;       /* 1 = ring overflowed; discard the batch */
    int      field_len_hint;   /* lines in the last complete field */
    uint32_t stage[CVBS_STAGE_LINES * CVBS_OUT_W];

    /* Precomputed per-standard / per-rate geometry.
     * These used to be recomputed from sample_rate_hz on every sample or every
     * line; they only change when the sample rate or the detected standard
     * changes, so fm_cvbs_apply_std() refreshes them once. */
    float    us_to_s;          /* sample_rate_hz * 1e-6 */
    float    w_sc;             /* 2*pi*fsc/fs */
    float    act_start;        /* first active-video sample, in samples */
    float    step;             /* line_buf samples per output pixel */
    float    sc_half_f;        /* 0.5*fs/fsc, fractional half-subcarrier */
    int      sc_margin;
    int      first_active;     /* first active field line (NTSC 20, PAL 24) */
    int      bp_s0, bp_s1;     /* back-porch window */
    int      st_s0, st_s1;     /* sync-tip window */
    int      cb0, cb1;         /* colour-burst window */
    int      min_hsync_s;      /* >= 2.0 us sync run */
    int      resync_run_s;     /* >= 3.5 us after V-sync */
    int      vsync_s;          /* >= 13.5 us broad pulse */
    float    line_limit;       /* nom_line_samples * 1.06 flywheel limit */
    /* Envelope tracking and the sync slice threshold follow AGC/fading, which
     * move far slower than the sample clock.  They are refreshed every 8th
     * sample instead of on every sample. */
    uint32_t env_tick;
    float    sync_thr_cur;
    /* cos/sin of the subcarrier LO at each output pixel position.  The pixel
     * grid (act_start + x*step) is fixed for a given standard and rate, so the
     * two transcendental approximations are hoisted out of the per-pixel loop. */
    float    lo_cos[CVBS_OUT_W];
    float    lo_sin[CVBS_OUT_W];
    /* Per-pixel sample positions for a full-length line: idx/frac for the centre
     * sample and for the two +/-half-subcarrier comb taps.  Removes three
     * float->int conversions and the position multiply from every pixel; a short
     * line falls back to the clamped scalar path. */
    int      px_idx[CVBS_OUT_W];
    float    px_frac[CVBS_OUT_W];
    int      px_ip[CVBS_OUT_W];
    float    px_fpf[CVBS_OUT_W];
    int      px_in[CVBS_OUT_W];
    float    px_fnf[CVBS_OUT_W];
    int      px_min_len;       /* line_len below this uses the scalar path */
    int      px_lo_ok;         /* 1 when the first pixel is past sc_margin */

    /* Colour killer state (burst power vs measured back-porch noise) */
    float    burst_cos;        /* latched burst reference, reused while in grace */
    float    burst_sin;
    float    colour_noise;     /* smoothed back-porch noise power, normalised */
    float    chroma_gain;      /* current chroma gain (telemetry) */
    int      colour_hold;      /* consecutive usable bursts, decays on a bad line */
    int      pal_odd;          /* PAL: V is inverted on this line (burst swung +45) */
    /* Progressive chroma: vertical U/V averaging over 2/4 lines as the SNR
     * drops, instead of an all-or-nothing colour gate.  Stage 0 full, 1 half
     * (2-line), 2 quarter (4-line), 3 mono. */
    int      chroma_stage;
    int      chroma_hist;      /* 1 once a colour line has filled the history */
    int      chroma_hist_idx;  /* ring slot of the current line */
    float    u_hist[4][CVBS_OUT_W], v_hist[4][CVBS_OUT_W];

    /* Telemetry / lock diagnostics */
    uint32_t hsync_count;
    uint32_t vsync_count;
    uint32_t frames_completed;  /* includes free-running wraps */
    uint32_t synced_fields;     /* vertical pulse with real horizontal sync */
    uint32_t field_start_hsync;
    /* Samples between the last two V-syncs.  This is the only measurement that
     * separates 50 Hz PAL (20.00 ms) from 59.94 Hz NTSC (16.68 ms) without
     * needing a full field in one buffer: the gap is in demod-rate samples, so
     * PAL = 307,200 and NTSC = 256,256 at 15.36 MSPS. */
    uint64_t sample_pos;
    uint64_t last_vsync_pos;
    uint32_t vsync_gap_samples;
    int      relock_row_offset; /* first complete field only, independent of line counts */
    /* Measured H-sync interval, averaged over many lines.  Independent of the
     * configured geometry: PAL is 983.04 samples/line at 15.36 MSPS, NTSC
     * 976.21 — a 0.7 % difference that needs ~1000 averaged lines to resolve.
     * line_avg_x100 holds the mean line length * 100. */
    uint64_t last_hsync_pos;
    uint64_t line_sum;
    uint32_t line_n;
    uint32_t line_avg_x100;
    uint32_t vbi_blanked;      /* vertical-interval lines drawn black */
    uint32_t interp_rows;      /* rows rebuilt from neighbours at field end */
    uint8_t  row_written[CVBS_OUT_H_MAX];  /* rows written in the current field */
    int      color_locked;
    float    last_burst_amp;
    float    est_snr_db;
    uint32_t last_seq;         /* continuous-intake sequence */
    int      seq_valid;
    /* Samples that elapsed between two capture windows (wall-clock, converted
     * by the caller). Keep the estimated row only inside a known field.
     * A gap of unknown size or one crossing a field needs a new V-sync. */
    uint32_t gap_missing_samples;

    /* Optional synchronous observer shared by all sample formats. The
     * framebuffer is complete only until decoding resumes. Do not re-enter. */
    void (*on_synced_field)(void *);
    void *field_context;
    /* One-based V-sync position of the first AUTO stream format change.
     * A seekable reader can revisit this field with the correct geometry. */
    uint64_t first_format_change;
} fm_cvbs_demod_t;

/* Initialize demodulator state for a given sample rate (e.g. 15360000 or 7680000). */
void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color);

/* Select NTSC/PAL by hand, or return to auto-detect (CVBS_STD_AUTO). */
void fm_cvbs_set_std(fm_cvbs_demod_t *d, cvbs_std_t std);

/* Declare a discontinuity between capture windows (samples were not delivered).
 * Lines decoded after this call are staged and placed from the next V-sync instead
 * of being written to a guessed row.  Safe to call when already unplaced. */
void fm_cvbs_reset_line(fm_cvbs_demod_t *d);

/* Process interleaved signed 16-bit I/Q pairs (count = number of complex samples).
 * Returns number of complete video fields finished during this call. */
int fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count);

/* As above, with the I/Q pair at iq[n * stride_i16] and the next word.
 * Strides below two mean packed input. DC offsets are subtracted with int16
 * saturation, matching the packed conversion. Consecutive calls may split a ring. */
int fm_cvbs_process_i16_strided(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count,
                                uint32_t stride_i16, int32_t dc_i, int32_t dc_q);

/* Process interleaved signed 8-bit I/Q pairs (count = number of complex samples).
 * Returns number of complete video fields finished during this call. */
int fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count);

/* Process already-demodulated FM-S8 phase bytes (count = number of samples).
 * 127 codes == pi radians (the AP FM-S8 contract).  Skips the discriminator
 * and feeds the same baseband/sync/colour pipeline. */
int fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count);

/* Optionally give the number of missing samples immediately before a
 * discontinuous push. Zero means unknown. A hint applies to one push only. */
void fm_cvbs_set_gap(fm_cvbs_demod_t *d, uint32_t missing_samples);

/* For streaming input, increment seq for contiguous chunks. On startup,
 * a sequence break of unknown length or a gap crossing the field boundary,
 * wait for the first real vertical pulse before accepting a complete field.
 * In AUTO a field that changes the detected standard establishes geometry
 * only. It is excluded from push results, completed/synced counts and callbacks.
 * Snapshot callers using fm_cvbs_reset_line keep their staged line placement. */
int fm_cvbs_push_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count, uint32_t seq);
/* Interleaved lanes as in process_i16_strided, using the streaming continuity gate. */
int fm_cvbs_push_i16_strided(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count,
                             uint32_t stride_i16, int32_t dc_i, int32_t dc_q, uint32_t seq);
int fm_cvbs_push_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count, uint32_t seq);
int fm_cvbs_push_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count, uint32_t seq);

/* Override the observer for this call, invoking on_field before the
 * next samples can overwrite its pixels. The return value still includes
 * free-running wraps for compatibility with fm_cvbs_push_phase_i8. */
int fm_cvbs_push_phase_stream(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count,
                              uint32_t seq, void (*on_field)(void *), void *context);

/* Convenience helper: scale active field (640 x out_h) into a target 640x360 ARGB canvas. */
void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px);

#ifdef ODJI_FM_CVBS_TEST
/* Host-test hook: render the current line_buf as one scanline.  Not built into the daemon. */
void fm_cvbs_decode_line_test(fm_cvbs_demod_t *d);
/* Host-test hook: run the field-end dropout repair. */
void fm_cvbs_interp_test(fm_cvbs_demod_t *d);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ODJI_FM_CVBS_DEMOD_H */
