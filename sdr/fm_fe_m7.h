/*
 * fm_fe_m7.h — fixed-point FM-CVBS front-end for the Sparrow2 AP (Cortex-M7)
 *
 * POC for poc-backlog.md 1.1: run the RF-hard part of the analog decode chain
 * inside the die so only demodulated video crosses USB. Motivation: measured
 * streaming tops out near 25.5 MB/s while 2x2 MIMO at 15.36 MSPS needs
 * 61.4 MB/s; demodulating on the M7 removes that ceiling.
 *
 * Pipeline per sample (integer only, no libc, no floats in the hot path):
 *   int16 I/Q -> odji_fm_s8_phase()   (existing 256-entry atan LUT, 127 codes = pi)
 *             -> CVBS, Q14 centered   (blanking = 0, sync tip = -8192)
 *             -> one-pole de-emphasis LPF (Q15)
 *             -> hysteresis sync detector (per-sample flag)
 *
 * Valid while 2*pi*dev/fs < pi (no phase aliasing): dev 4 MHz @ 15.36 MSPS and
 * dev 2 MHz @ 7.68 MSPS both hold. State is ~40 bytes; no allocation.
 */
#ifndef ODJI_FM_FE_M7_H
#define ODJI_FM_FE_M7_H

#include <stdint.h>
#include "fm_s8_ap.h"

typedef struct {
    /* configuration (set before fm_fe_m7_init) */
    uint32_t sample_rate_hz;
    uint32_t dev_hz;        /* FM deviation, Hz (4_000_000 typical at bw4) */
    uint32_t lpf_hz;        /* de-emphasis cutoff, 0 = 2 MHz default */
    int      invert_fm;     /* 0 = sync tip at lowest frequency (standard FPV) */

    /* derived at init */
    int32_t  gain_q14;      /* phase code -> Q14 CVBS: fs*16384/(508*dev) */
    int32_t  lpf_alpha_q15;
    int16_t  sync_enter;    /* Q14 centered; below -> sync run starts */
    int16_t  sync_exit;     /* Q14 centered; above -> sync run breaks */
    uint32_t sync_min_run;  /* samples (2 us worth by default) */

    /* state (carries across fm_fe_m7_run calls) */
    int16_t  prev_i, prev_q;
    int32_t  lpf_y;
    int      in_sync;
    uint32_t run_cnt;

    /* telemetry */
    uint32_t sync_edges;    /* falling->rising sync transitions seen */
} fm_fe_m7_t;

/* Fill defaults from sample_rate_hz/dev_hz/lpf_hz/invert_fm. Call once. */
void fm_fe_m7_init(fm_fe_m7_t *fe);

/* Process n interleaved int16 I/Q samples. Outputs, when non-NULL:
 *   cvbs_out[i]  Q14 centered (blanking ~0, sync tip ~-8192, white ~+8192)
 *   sync_out[i]  bit0 = currently inside a qualified sync pulse
 * Returns samples processed. Chunk boundaries are free (state carries). */
int fm_fe_m7_run(fm_fe_m7_t *fe, const int16_t *iq, uint32_t n,
                 int16_t *cvbs_out, uint8_t *sync_out);

#endif /* ODJI_FM_FE_M7_H */
