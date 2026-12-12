/*
 * analog_offline.c — host-side decoder for the three live routes.
 *
 *   analog_offline host16 <in.iq>  <out.ppm> [rate_hz] [word|mrc]
 *   analog_offline host8  <in.iq8> <out.ppm> [rate_hz]
 *   analog_offline ap8    <in.s8>  <out.ppm> [rate_hz]
 *
 * host16 expects 2x2 int16 captures (8 bytes per sample pair) and decodes the
 * selected word.  host8 expects interleaved int8 I/Q.  ap8 expects the AP
 * FM-S8 phase bytes (127 codes == pi).  This is the offline companion to the
 * RAW route and to s2_usb3_ctl iq/stream/demods8 captures.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fm_cvbs_demod.h"
#include "analog_routes.h"

/* Non-overlapping MRC windows, anchored at sample zero. Re-estimate on
 * the final short window too. The demodulator stays live across windows. */
enum { BLOCK_SAMPLES = 65536, MRC_PAIRS = 1048576 };

static int replay(FILE *f, odji_route_t route, int word, int mrc,
                  fm_cvbs_demod_t *d, uint64_t *fields, uint64_t pal_boundary)
{
    const size_t width = route == ODJI_ROUTE_AP_S8 ? 1 :
                         route == ODJI_ROUTE_HOST_I8 ? 2 : 8;
    const size_t capacity = width * (mrc ? MRC_PAIRS : BLOCK_SAMPLES);
    struct stat st;
    if (fstat(fileno(f), &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size % width) {
        fprintf(stderr, "expected a nonempty file of complete %zu-byte samples\n", width);
        return 1;
    }
    uint64_t remaining = st.st_size;
    if (pal_boundary) {
        /* AUTO initially assumes NTSC. Revisit only the PAL field ending
         * at the first change, even if a long unsynchronized tail follows.
         * V-sync detection lags its leading edge by at least vsync_s. */
        uint64_t span = d->sample_rate_hz / 50u + d->vsync_s;
        uint64_t start = pal_boundary > span ? pal_boundary - span : 0;
        if (start < (uint64_t)d->vsync_s) start = 0;
        if (pal_boundary > remaining / width || fseeko(f, (off_t)(start * width), SEEK_SET)) {
            fprintf(stderr, "cannot revisit first PAL field\n");
            return 1;
        }
        remaining -= start * width;
        uint64_t window = (pal_boundary - start + (uint64_t)d->nom_line_samples) * width;
        if (remaining > window) remaining = window;
    }
    int16_t *buf = malloc(capacity);
    if (!buf) {
        perror("allocate replay buffer");
        return 1;
    }
    uint32_t seq = 0;
    while (remaining) {
        size_t bytes = remaining < capacity ? (size_t)remaining : capacity;
        if (fread(buf, 1, bytes, f) != bytes) {
            fprintf(stderr, "short read or input error\n");
            free(buf);
            return 1;
        }
        remaining -= bytes;
        uint32_t n = (uint32_t)(bytes / width);
        seq++;
        if (route == ODJI_ROUTE_HOST_I8)
            *fields += fm_cvbs_push_i8(d, (const int8_t *)buf, n, seq);
        else if (route == ODJI_ROUTE_AP_S8)
            *fields += fm_cvbs_push_phase_i8(d, (const int8_t *)buf, n, seq);
        else if (mrc) {
            odji_mrc_i16(buf, n, buf);
            *fields += fm_cvbs_push_i16(d, buf, n, seq);
        } else {
            *fields += fm_cvbs_push_i16_strided(d, buf + 2 * word, n, 4, 0, 0, seq);
        }
    }
    free(buf);
    if ((!pal_boundary && fgetc(f) != EOF) || ferror(f)) {
        fprintf(stderr, "input grew or read failed\n");
        return 1;
    }
    return 0;
}

/* A short final window can contain part of the next field. Only take a
 * snapshot at a confirmed boundary, while the completed pixels are intact. */
static struct {
    uint32_t fb[CVBS_OUT_W * CVBS_OUT_H_MAX];
    int height, color;
    uint64_t count;
} last;

static void save_field(void *context)
{
    const fm_cvbs_demod_t *d = context;
    /* The initial envelope can look like V-sync when a capture begins
     * in active video. Require a plausible pulse interval before trusting
     * that first pair. Allow whole-line and interlaced half-line timing. */
    if (d->vsync_count == 2 && d->last_vsync_pos - d->vsync_gap_samples < d->nom_line_samples) {
        float lines = d->vsync_gap_samples / d->nom_line_samples;
        int nominal = d->detected_std == CVBS_STD_PAL ? 312 : 262;
        if (lines < nominal - 0.5f || lines > nominal + 1.0f) return;
    }
    last.height = d->out_h;
    last.color = d->color_locked;
    last.count++;
    memcpy(last.fb, d->fb, sizeof(uint32_t) * CVBS_OUT_W * last.height);
}

static int write_ppm(const char *path)
{
    /* Publish only after a successful close. link never replaces an existing
     * path, including the capture itself, hard links and dangling symlinks. */
    char *tmp = malloc(strlen(path) + sizeof(".XXXXXX"));
    if (!tmp) return -1;
    sprintf(tmp, "%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) { free(tmp); return -1; }
    FILE *f = fdopen(fd, "wb");
    int failed = 1;
    if (f) {
        int h = last.height;
        failed = fprintf(f, "P6\n%d %d\n255\n", CVBS_OUT_W, h) < 0;
        for (int y = 0; !failed && y < h; y++) {
            uint8_t row[CVBS_OUT_W * 3];
            for (int x = 0; x < CVBS_OUT_W; x++) {
                uint32_t p = last.fb[y * CVBS_OUT_W + x];
                row[3*x] = (uint8_t)(p >> 16);
                row[3*x+1] = (uint8_t)(p >> 8);
                row[3*x+2] = (uint8_t)p;
            }
            failed = fwrite(row, 1, sizeof(row), f) != sizeof(row);
        }
        if (ferror(f) || fflush(f)) failed = 1;
        if (fclose(f)) failed = 1;
        if (!failed) failed = link(tmp, path);
    } else {
        close(fd);
    }
    if (unlink(tmp)) perror("remove temporary PPM");
    free(tmp);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc < 4 || argc > 6) {
        fprintf(stderr,
                "Usage: %s <host16|host8|ap8> <in> <new.ppm> [rate_hz] [0|1|mrc]\n"
                "  host16: 2x2 int16 I/Q (8 B/pair), word 0/1 or mrc\n"
                "  host8 : interleaved int8 I/Q (2 B/sample)\n"
                "  ap8   : FM-S8 phase bytes (1 B/sample)\n", argv[0]);
        return 2;
    }
    odji_route_t route = odji_route_parse(argv[1]);
    if (route == ODJI_ROUTE_RAW || route >= ODJI_ROUTE_COUNT) {
        fprintf(stderr, "unknown route '%s'\n", argv[1]);
        return 2;
    }
    uint32_t rate = route == ODJI_ROUTE_HOST_I8 ? 7680000u : 15360000u;
    if (argc >= 5) {
        char *end;
        errno = 0;
        unsigned long value = strtoul(argv[4], &end, 0);
        /* At 32 MSPS a PAL line fills all 2048 entries of line_buf. */
        if (argv[4][0] < '0' || argv[4][0] > '9' || *end || errno ||
            !value || value > 32000000u) {
            fprintf(stderr, "invalid rate '%s'\n", argv[4]);
            return 2;
        }
        rate = (uint32_t)value;
    }
    int mrc = argc == 6 && !strcmp(argv[5], "mrc");
    int word = argc == 6 && !strcmp(argv[5], "1");
    if (argc == 6 && ((route != ODJI_ROUTE_HOST_I16 && route != ODJI_ROUTE_HOST_I16_RAW) ||
                      (!mrc && !word && strcmp(argv[5], "0")))) {
        fprintf(stderr, "only host16 supports word 0, 1 or mrc\n");
        return 2;
    }
    struct stat st;
    if (!*argv[3] || !lstat(argv[3], &st) || errno != ENOENT) {
        fprintf(stderr, "output exists or is inaccessible: %s\n", argv[3]);
        return 1;
    }
    if (stat(argv[2], &st) || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "input must be a regular capture file\n");
        return 1;
    }
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 1; }
    static fm_cvbs_demod_t d;
    uint64_t fields = 0;
    fm_cvbs_init(&d, rate, 1);
    d.on_synced_field = save_field;
    d.field_context = &d;
    int failed = replay(f, route, word, mrc, &d, &fields, 0);
    if (!failed && !last.count && d.first_format_change) {
        uint64_t boundary = d.first_format_change;
        fm_cvbs_init(&d, rate, 1);
        fm_cvbs_set_std(&d, CVBS_STD_PAL);
        fm_cvbs_set_std(&d, CVBS_STD_AUTO);
        d.on_synced_field = save_field;
        d.field_context = &d;
        fields = 0;
        failed = replay(f, route, word, mrc, &d, &fields, boundary);
    }
    if (fclose(f) || failed) return 1;

    if (!last.count) {
        fprintf(stderr, "no complete synchronized field, no image written\n");
        return 1;
    }
    printf("route=%s rate=%u fields=%" PRIu64 " synced=%" PRIu64
           " hsync=%u vsync=%u color=%d out=%dx%d\n",
           odji_route_name(route), rate, fields, last.count, d.hsync_count,
           d.vsync_count, last.color, CVBS_OUT_W, last.height);
    if (write_ppm(argv[3]) != 0) {
        fprintf(stderr, "cannot write %s\n", argv[3]);
        return 1;
    }
    printf("wrote %s\n", argv[3]);
    return 0;
}
