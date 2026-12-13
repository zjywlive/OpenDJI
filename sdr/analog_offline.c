/*
 * analog_offline.c — host-side decoder for the three live routes.
 *
 *   analog_offline host16 <in.iq>  <out.ppm> [rate_hz] [word|mrc]
 *   analog_offline host8  <in.iq8> <out.ppm> [rate_hz]
 *   analog_offline ap8    <in.s8>  <out.ppm> [rate_hz]
 *   analog_offline --y4m <route> <in> <out.y4m> [rate_hz] [word|mrc]
 *
 * The default PPM is the last synchronized field. Y4M records one
 * progressive frame per accepted field at the nominal field rate.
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

static struct {
    const char *path;
    char *tmp;
    FILE *file;
    int y4m, failed;
    cvbs_std_t standard;
} output;

static int open_output(void)
{
    char *tmp = malloc(strlen(output.path) + sizeof(".XXXXXX"));
    if (!tmp) return 1;
    sprintf(tmp, "%s.XXXXXX", output.path);
    int fd = mkstemp(tmp);
    if (fd < 0) { free(tmp); return 1; }
    output.tmp = tmp;
    output.file = fdopen(fd, "wb");
    if (!output.file) { close(fd); return 1; }
    return 0;
}

static int finish_output(int failed)
{
    if (output.file) {
        if (fflush(output.file) || ferror(output.file)) failed = 1;
        if (fclose(output.file)) failed = 1;
        /* Publish only after a successful close, without replacing any path. */
        if (!failed && link(output.tmp, output.path)) failed = 1;
    }
    if (output.tmp) {
        /* A cleanup warning cannot undo a successful link. */
        if (unlink(output.tmp)) perror("remove temporary output");
        free(output.tmp);
    }
    return failed;
}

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
        if (output.failed) { free(buf); return 1; }
    }
    free(buf);
    if ((!pal_boundary && fgetc(f) != EOF) || ferror(f)) {
        fprintf(stderr, "input grew or read failed\n");
        return 1;
    }
    return 0;
}

/* A short final window can contain part of the next field. Only take a
 * snapshot at a confirmed boundary, while the completed pixels are intact.
 * PPM and Y4M never need their frame buffers at the same time. */
enum { VIDEO_H = 480, ROW_SCALE = 2 * VIDEO_H };
static union {
    uint32_t ppm[CVBS_OUT_W * CVBS_OUT_H_MAX];
    uint8_t y4m[CVBS_OUT_W * VIDEO_H * 3 / 2];
} pixels;

static struct {
    int height, color;
    uint64_t count;
} last;

static const char *frame_rate(void)
{
    return output.standard == CVBS_STD_PAL ? "50:1" : "60000:1001";
}

static int blend(int a, int b, int weight)
{
    return (a * (ROW_SCALE - weight) + b * weight + ROW_SCALE / 2) / ROW_SCALE;
}

static int write_frame(const fm_cvbs_demod_t *d)
{
    if (!output.file) {
        output.standard = d->detected_std;
        if (open_output() ||
            fprintf(output.file, "YUV4MPEG2 W%d H%d F%s Ip A1:1 C420jpeg\n",
                    CVBS_OUT_W, VIDEO_H, frame_rate()) < 0) return 1;
    } else if (d->detected_std != output.standard) {
        fprintf(stderr, "mixed PAL and NTSC synchronized fields; rejecting video\n");
        return 1;
    }

    enum { W = CVBS_OUT_W, N = W * VIDEO_H };
    int cb[W / 2], cr[W / 2];
    for (int y = 0; y < VIDEO_H; y++) {
        /* Map pixel centers to (y + 0.5) * out_h / VIDEO_H - 0.5. */
        int pos = (2 * y + 1) * d->out_h - VIDEO_H;
        int end = (d->out_h - 1) * ROW_SCALE;
        if (pos < 0) pos = 0;
        if (pos > end) pos = end;
        const uint32_t *top = d->fb + (pos / ROW_SCALE) * W;
        const uint32_t *bottom = pos == end ? top : top + W;
        int weight = pos % ROW_SCALE;
        for (int x = 0; x < W; x++) {
            uint32_t a = top[x], b = bottom[x];
            int r = blend((a >> 16) & 255, (b >> 16) & 255, weight);
            int g = blend((a >> 8) & 255, (b >> 8) & 255, weight);
            int blue = blend(a & 255, b & 255, weight);
            /* Limited-range BT.601. Average unrounded chroma over each
             * 2x2 block, adding the offset before division to stay positive. */
            pixels.y4m[y * W + x] = 16 + (66*r + 129*g + 25*blue + 128) / 256;
            int k = x / 2;
            if (!(y & 1) && !(x & 1)) cb[k] = cr[k] = 128 * 1024 + 512;
            cb[k] += -38*r - 74*g + 112*blue;
            cr[k] += 112*r - 94*g - 18*blue;
            if ((y & 1) && (x & 1)) {
                int i = (y / 2) * (W / 2) + k;
                pixels.y4m[N + i] = cb[k] / 1024;
                pixels.y4m[N + N / 4 + i] = cr[k] / 1024;
            }
        }
    }
    return fputs("FRAME\n", output.file) == EOF ||
           fwrite(pixels.y4m, 1, sizeof(pixels.y4m), output.file) != sizeof(pixels.y4m) ||
           ferror(output.file);
}

static void save_field(void *context)
{
    const fm_cvbs_demod_t *d = context;
    if (output.failed) return;
    /* The initial envelope can look like V-sync when a capture begins
     * in active video. Require a plausible pulse interval before trusting
     * that first pair. Allow whole-line and interlaced half-line timing. */
    if (d->vsync_count == 2 && d->last_vsync_pos - d->vsync_gap_samples < d->nom_line_samples) {
        float lines = d->vsync_gap_samples / d->nom_line_samples;
        int nominal = d->detected_std == CVBS_STD_PAL ? 312 : 262;
        if (lines < nominal - 0.5f || lines > nominal + 1.0f) return;
    }
    if (output.y4m) {
        if (write_frame(d)) { output.failed = 1; return; }
    } else {
        memcpy(pixels.ppm, d->fb, sizeof(uint32_t) * CVBS_OUT_W * d->out_h);
    }
    last.height = d->out_h;
    last.color = d->color_locked;
    last.count++;
}

static int write_ppm(void)
{
    if (open_output()) return 1;
    FILE *f = output.file;
    if (fprintf(f, "P6\n%d %d\n255\n", CVBS_OUT_W, last.height) < 0) return 1;
    for (int y = 0; y < last.height; y++) {
        uint8_t row[CVBS_OUT_W * 3];
        for (int x = 0; x < CVBS_OUT_W; x++) {
            uint32_t p = pixels.ppm[y * CVBS_OUT_W + x];
            row[3*x] = (uint8_t)(p >> 16);
            row[3*x+1] = (uint8_t)(p >> 8);
            row[3*x+2] = (uint8_t)p;
        }
        if (fwrite(row, 1, sizeof(row), f) != sizeof(row)) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *program = argv[0];
    output.y4m = argc > 1 && !strcmp(argv[1], "--y4m");
    if (output.y4m) { argc--; argv++; }
    if (argc < 4 || argc > 6) {
        fprintf(stderr,
                "Usage: %s [--y4m] <host16|host16raw|host8|ap8> <in> <new.ppm|new.y4m> [rate_hz] [0|1|mrc]\n"
                "  --y4m: all synchronized fields as video (default: last field as PPM)\n"
                "  host16/host16raw: 2x2 int16 I/Q (8 B/pair), word 0/1 or mrc\n"
                "  host8 : interleaved int8 I/Q (2 B/sample)\n"
                "  ap8   : FM-S8 phase bytes (1 B/sample)\n", program);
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
    output.path = argv[3];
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
    if (fclose(f)) { perror("close input"); failed = 1; }
    if (!failed && !last.count) {
        fprintf(stderr, "no complete synchronized field, no %s written\n",
                output.y4m ? "video" : "image");
        failed = 1;
    }
    if (!failed && !output.y4m) output.failed = write_ppm();
    if (finish_output(failed || output.failed)) {
        if (!failed || output.failed) fprintf(stderr, "cannot write %s\n", output.path);
        return 1;
    }
    printf("route=%s rate=%u fields=%" PRIu64 " synced=%" PRIu64
           " hsync=%u vsync=%u color=%d out=%dx%d",
           odji_route_name(route), rate, fields, last.count, d.hsync_count,
           d.vsync_count, last.color, CVBS_OUT_W, output.y4m ? VIDEO_H : last.height);
    if (output.y4m) printf(" frames=%" PRIu64 " fps=%s", last.count, frame_rate());
    printf("\nwrote %s\n", output.path);
    return 0;
}
