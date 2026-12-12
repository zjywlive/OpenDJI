/* Host-only diversity replay. Run ./run_quality.sh > results.csv.
 * Reuse the fixture's static generator and cropped luma metric without
 * invoking its standalone benchmark, dump options or file I/O. */
#define main cvbs_fixture_main
#include "test_fm_cvbs.c"
#undef main
#include "analog_routes.h"

enum { RATE = 15360000, WINDOW = 65536, FIELDS = 4 };
enum scenario { BOTH, FLIP, VIDEO0, VIDEO1 };
enum method { POWER, DIV, MRC, METHODS };

static void decode_lane(fm_cvbs_demod_t *d, const int16_t *pair, uint32_t n, int lane)
{
    const int16_t *p = pair + 2*lane;
    int64_t si = 0, sq = 0;
    for (uint32_t k = 0; k < n; k++) {
        si += p[4*k];
        sq += p[4*k+1];
    }
    fm_cvbs_process_i16_strided(d, p, n, 4, si/n, sq/n);
}

static int replay(const uint32_t *ref, int pal, int snr, enum scenario scene,
                  const int16_t *video, const int16_t *other, uint32_t count)
{
    static const char *names[] = {"dual90", "phase_flip", "video0", "video1"};
    static const char *methods[] = {"power", "div", "mrc"};
    static fm_cvbs_demod_t d[METHODS];
    static int16_t pair[4*WINDOW], out[2*WINDOW];
    odji_rx_state state = {0};
    unsigned windows = 0, combined = 0, correct[METHODS] = {0}, probes = 0;
    uint64_t energy[2] = {0};
    int good = scene >= VIDEO0 ? (int)scene - VIDEO0 : -1;
    for (int m = 0; m < METHODS; m++) fm_cvbs_init(&d[m], RATE, 1);

    for (uint32_t off = 0; off < count; off += WINDOW) {
        uint32_t n = count - off < WINDOW ? count - off : WINDOW;
        for (uint32_t k = 0; k < n; k++) {
            int16_t *p = pair + 4*k;
            uint32_t i = 2*(off+k);
            /* Half scale leaves headroom for the 2x RMS noise lane. */
            int lane = good == 1 ? 2 : 0;
            p[lane] = video[i]/2;
            p[lane+1] = video[i+1]/2;
            if (good >= 0) {
                p[2-lane] = other[i];
                p[3-lane] = other[i+1];
            } else {
                /* Independent AWGN on the same scene, +90 degrees.
                 * FLIP reverses that phase halfway through each window. */
                int sign = scene == FLIP && k >= n/2 ? -1 : 1;
                p[2] = -sign * other[i+1]/2;
                p[3] =  sign * other[i]/2;
            }
        }
        uint64_t a, b;
        int probe = odji_div_choose(pair, n, &a, &b);
        energy[0] += a; energy[1] += b;
        int power = b > a;
        int div = odji_select_lane(&state, odji_iq_quality(pair, n, 0),
                                   odji_iq_quality(pair, n, 1),
                                   sqrt((double)a/(n/4)), sqrt((double)b/(n/4)), n);
        int mrc = odji_mrc_i16_selected(pair, n, div, out);
        if (mrc < 0) return 1;
        windows++;
        combined += mrc == 2;
        probes += probe == good;
        correct[POWER] += power == good;
        correct[DIV] += div == good;
        correct[MRC] += mrc == good;
        decode_lane(&d[POWER], pair, n, power);
        decode_lane(&d[DIV], pair, n, div);
        fm_cvbs_process_i16(&d[MRC], out, n);
    }

    double ratio = (double)energy[1] / energy[0];
    int failed = combined != (scene == BOTH ? windows : 0);
    if (good >= 0) {
        double noise_ratio = good ? 1/ratio : ratio;
        failed |= noise_ratio < 3.7 || noise_ratio > 4.3 || correct[POWER] != 0 ||
                  probes != windows;
    }
    for (int m = 0; m < METHODS; m++) {
        double psnr = compute_luma_psnr_h(ref, d[m].fb, pal ? 288 : 240);
        int ok = d[m].synced_fields >= FIELDS-1 &&
                 d[m].detected_std == (pal ? CVBS_STD_PAL : CVBS_STD_NTSC) &&
                 d[m].color_locked && psnr >= 20;
        if (good >= 0 && m == POWER) ok = d[m].synced_fields == 0;
        if (good >= 0 && m != POWER) ok &= correct[m] == windows;
        failed |= !ok;
        printf("%s,%s,%d,%s,%.3f,%u,%d,%u,%u,%d,%.2f\n",
               pal ? "PAL" : "NTSC", names[scene], snr, methods[m], ratio, windows,
               good < 0 ? -1 : (int)correct[m], m == MRC ? combined : 0,
               d[m].synced_fields, d[m].color_locked, psnr);
    }
    if (failed) fprintf(stderr, "FAIL %s %s %d dB (probe hits %u/%u)\n",
                        pal ? "PAL" : "NTSC", names[scene], snr, probes, windows);
    return failed;
}

int main(void)
{
    static uint32_t ntsc[640*240], pal_ref[640*288];
    make_ref_image(ntsc);
    for (int y = 0; y < 288; y++)
        memcpy(pal_ref + y*640, ntsc + y*240/288*640, 640*sizeof(*ntsc));

    int failures = 0;
    puts("standard,scene,snr_db,method,p1_over_p0,windows,video_lane_hits,mrc_windows,synced_fields,color_locked,luma_psnr_db");
    for (int pal = 0; pal <= 1; pal++) {
        const uint32_t *ref = pal ? pal_ref : ntsc;
        const int levels[] = {25, 18, 12};
        for (unsigned j = 0; j < sizeof levels / sizeof levels[0]; j++) {
            int snr = levels[j];
            uint32_t n = 0, n2 = 0;
            g_rng = 0x13572468u;
            int16_t *a = synthesize_fm_iq_std(ref, RATE, FIELDS, snr, 180000, 4000000,
                                              0, 1, 0, pal, &n);
            int16_t *b = synthesize_fm_iq_std(ref, RATE, FIELDS, snr, 180000, 4000000,
                                              0, 1, 0, pal, &n2);
            if (!a || !b || n != n2) {
                free(a); free(b);
                fputs("Cannot generate matched video fixtures\n", stderr);
                return 1;
            }
            failures += replay(ref, pal, snr, BOTH, a, b, n);
            failures += replay(ref, pal, snr, FLIP, a, b, n);
            /* Match 4x total noisy video power after the 1/2 video scaling.
             * Reuse identical samples for both lane permutations. */
            double sigma = 9000 * sqrt((1 + pow(10, -snr/10.0))/2);
            for (uint32_t i = 0; i < 2*n; i++) {
                double x = sigma * rand_gauss();
                b[i] = x > 32767 ? 32767 : x < -32768 ? -32768 : (int16_t)x;
            }
            failures += replay(ref, pal, snr, VIDEO0, a, b, n);
            failures += replay(ref, pal, snr, VIDEO1, a, b, n);
            free(a); free(b);
        }
    }
    fprintf(stderr, "Diversity replay: %d failed scenarios\n", failures);
    return failures != 0 || fflush(stdout) != 0;
}
