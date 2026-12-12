/*
 * fm_fe_m7.c — fixed-point FM-CVBS front-end for the Sparrow2 AP (Cortex-M7).
 * See fm_fe_m7.h for the pipeline and the rationale (poc-backlog.md 1.1).
 */
#include "fm_fe_m7.h"

void fm_fe_m7_init(fm_fe_m7_t *fe)
{
    /* All arithmetic in 32 bits via the kHz domain: a 64-bit divide would
     * pull in __aeabi_uldivmod, which does not exist in the -nostdlib hook
     * (same constraint as isqrt32 in s2_ap_hook.c). */
    uint32_t fs_khz  = fe->sample_rate_hz / 1000u;
    uint32_t dev_khz = (fe->dev_hz ? fe->dev_hz : 4000000u) / 1000u;
    uint32_t fc_khz  = (fe->lpf_hz ? fe->lpf_hz : 2000000u) / 1000u;

    /* gain_q14 = fs * 16384 / (508 * dev); kHz keeps every product < 2^32
     * for device-realistic rates (fs <= 61.44 MSPS, dev <= 8 MHz). */
    fe->gain_q14 = (int32_t)(fs_khz * 16384u / (508u * dev_khz));

    /* One-pole LPF, alpha ~= 2*pi*fc/fs in Q15 (fc << fs assumption). */
    fe->lpf_alpha_q15 = (int32_t)((62832u * fc_khz / 10000u) * 32768u / fs_khz);
    if (fe->lpf_alpha_q15 > 32767) fe->lpf_alpha_q15 = 32767;

    /* Sync thresholds as fractions of the sync-tip depth (-8192 Q14). */
    {
        int32_t tip = fe->invert_fm ? 8192 : -8192;
        fe->sync_enter = (int16_t)(tip * 7 / 10);   /* 70% toward blanking */
        fe->sync_exit  = (int16_t)(tip * 5 / 10);   /* 50% toward blanking */
    }

    /* 2 us minimum run to qualify a sync pulse. */
    fe->sync_min_run = fe->sample_rate_hz / 500000u;
    if (fe->sync_min_run < 4u) fe->sync_min_run = 4u;

    fe->prev_i = 0;
    fe->prev_q = 0;
    fe->lpf_y  = 0;
    fe->in_sync = 0;
    fe->run_cnt = 0;
    fe->sync_edges = 0;
}

int fm_fe_m7_run(fm_fe_m7_t *fe, const int16_t *iq, uint32_t n,
                 int16_t *cvbs_out, uint8_t *sync_out)
{
    if (!fe || !iq) return -1;
    if (n == 0u) return 0;

    for (uint32_t s = 0; s < n; s++) {
        int16_t i = iq[2u * s];
        int16_t q = iq[2u * s + 1u];

        int8_t code = odji_fm_s8_phase(fe->prev_i, fe->prev_q, i, q);
        fe->prev_i = i;
        fe->prev_q = q;

        int32_t v = (int32_t)code * fe->gain_q14;   /* Q14 centered */
        if (fe->invert_fm) v = -v;
        if (v >  16383) v =  16383;                 /* keep overshoot headroom */
        if (v < -16384) v = -16384;

        /* One-pole LPF: y += alpha * (x - y), Q15. */
        fe->lpf_y += (fe->lpf_alpha_q15 * (v - fe->lpf_y)) >> 15;
        int32_t y = fe->lpf_y;

        /* Hysteresis sync detector with a minimum-pulse run. */
        if (!fe->in_sync) {
            if (y <= fe->sync_enter) {
                fe->run_cnt++;
                if (fe->run_cnt >= fe->sync_min_run) {
                    fe->in_sync = 1;
                    fe->sync_edges++;
                }
            } else {
                fe->run_cnt = 0;
            }
        } else {
            if (y >= fe->sync_exit) {
                fe->in_sync = 0;
                fe->run_cnt = 0;
            }
        }

        if (cvbs_out) cvbs_out[s] = (int16_t)y;
        if (sync_out) sync_out[s] = (uint8_t)(fe->in_sync ? 1u : 0u);
    }
    return (int)n;
}
