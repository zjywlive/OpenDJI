/* SPDX-License-Identifier: GPL-3.0-or-later
 * OpenDJI bridge for the AnalG3N decoder and MJPEG encoder. No USB or device I/O.
 * Read signed phase bytes from stdin or a producer's local canvas. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "sdr/cvbs/cvbs.h"
#include "sdr/dvr_mjpeg.h"
#include "../../sdr/canvas_shm.h"

static volatile sig_atomic_t stopped;
static void finish(int sig) { (void)sig; stopped = 1; }

static FILE *avi;
static uint32_t frames, bytes, rate;
static dvr_idx_entry_t index_entries[DVR_MAX_FRAMES];
static unsigned char jpeg[DVR_JPEG_CAP];
static void fail(const char *msg) { perror(msg); exit(1); }

static void put(const void *data, size_t n)
{
    if (fwrite(data, 1, n, avi) != n) fail("AVI write");
}

static void header(uint32_t idx_bytes)
{
    unsigned char h[DVR_AVI_HDR_SIZE];
    dvr_build_avi_header(h, DVR_W, DVR_H, rate, frames, bytes, idx_bytes);
    if (fseek(avi, 0, SEEK_SET)) fail("AVI rewind");
    put(h, sizeof h);
    if (fseek(avi, 0, SEEK_END)) fail("AVI seek");
}

static void record(const uint32_t *px)
{
    uint32_t n = dvr_encode_jpeg_argb(px, DVR_W, DVR_H, jpeg, sizeof jpeg);
    if (!n || n > sizeof jpeg) { fprintf(stderr, "frame exceeds JPEG buffer\n"); exit(1); }
    uint32_t padded = n + (n & 1u);
    unsigned char chunk[8] = {'0','0','d','c'};
    dvr_le32(chunk + 4, n);
    put(chunk, 8);
    put(jpeg, n);
    if (n & 1u) put("", 1);
    index_entries[frames++] = (dvr_idx_entry_t){bytes + 4, n};
    bytes += 8 + padded;
    if (frames % rate == 0) header(0);
    if (frames == DVR_MAX_FRAMES || bytes > UINT32_MAX - 1024u * 1024u) stopped = 1;
}

static void finalize(void)
{
    unsigned char idx[8] = {'i','d','x','1'};
    dvr_le32(idx + 4, 16u * frames);
    put(idx, sizeof idx);
    for (uint32_t i = 0; i < frames; i++) {
        unsigned char e[16] = {'0','0','d','c',16};
        dvr_le32(e + 8, index_entries[i].offset);
        dvr_le32(e + 12, index_entries[i].size);
        put(e, sizeof e);
    }
    header(8 + 16 * frames);
    if (fclose(avi)) fail("AVI close");
    fprintf(stderr, "%u frames, %u fps\n", frames, rate);
}

/* Read an atomic-rename or seqlock canvas. Repeat the last complete frame
 * at a fixed cadence while a writer is publishing the next one. */
static int read_frame(const char *path, odji_canvas_shm_t *dst)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    odji_canvas_hdr_t before, after;
    int ok = pread(fd, &before, sizeof before, 0) == sizeof before &&
        before.magic == ODJI_CANVAS_MAGIC && before.w == DVR_W && before.h == DVR_H &&
        (before.reserved[0] != 1 || !(before.seq & 1)) &&
        pread(fd, dst, sizeof *dst, 0) == sizeof *dst &&
        pread(fd, &after, sizeof after, 0) == sizeof after &&
        before.seq == dst->hdr.seq && before.seq == after.seq;
    close(fd);
    return ok;
}

static void capture(const char *path, int limit, odji_canvas_shm_t *snap)
{
    static uint32_t last[ODJI_CANVAS_PIXELS];
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!stopped && (!limit || frames < (uint32_t)limit)) {
        if (!frames || read_frame(path, snap)) memcpy(last, snap->pixels, sizeof last);
        record(last);
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t ns = (int64_t)frames * 1000000000 / rate -
            ((now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec);
        if (ns > 0) nanosleep(&(struct timespec){ns / 1000000000, ns % 1000000000}, NULL);
    }
}

static void decode(cvbs_cfg_t *cfg, odji_canvas_shm_t *out, int wide)
{
    static uint8_t ring[1 << 20];
    static uint32_t native[CVBS_W * CVBS_H_MAX * 2], pixels[ODJI_CANVAS_PIXELS];
    cvbs_view_t view = {.buf = ring, .mask = sizeof ring - 1};
    cvbs_t *d = calloc(1, cvbs_sizeof());
    if (!d) fail("decoder");
    cvbs_init(d, cfg);
    while (!stopped) {
        size_t offset = view.wr & view.mask;
        size_t room = sizeof ring - offset;
        size_t n = fread(ring + offset, 1, room < 16384 ? room : 16384, stdin);
        if (!n) {
            if (ferror(stdin) && !stopped) fail("phase input");
            break;
        }
        view.wr += n;
        view.floor = view.wr > sizeof ring ? view.wr - sizeof ring : 0;
        for (int step = 0; step < 64 && !stopped && cvbs_need(d) <= view.wr; step++) {
            cvbs_out_t o;
            cvbs_step(d, &view, &o);
            if (!o.field_done) continue;
            if (cfg->deint == CVBS_DEINT_BOB) cvbs_blit_640x360(d, pixels, wide);
            else {
                int rows, height, full;
                cvbs_native_geometry(d, &rows, &height, &full);
                cvbs_render_native_rows(d, native, CVBS_W, 0, rows);
                unsigned w = wide ? 640 : 480, left = (640 - w) / 2;
                for (unsigned y = 0; y < DVR_H; y++)
                    for (unsigned x = 0; x < DVR_W; x++)
                        pixels[y * DVR_W + x] = (x < left || x >= left+w) ? 0xff000000 :
                            native[(y * rows / DVR_H) * CVBS_W + (x-left) * CVBS_W / w];
            }
            if (!frames) rate = cvbs_stats(d)->std == CVBS_PAL ? 50 : 60;
            if (out) odji_canvas_shm_publish(out, 1, 0, 0, 0, o.locked ? 100 : 0, pixels);
            record(pixels);
        }
    }
    free(d);
}

int main(int argc, char **argv)
{
    const char *src = NULL, *dst = NULL;
    int limit = 0, wide = 1;
    cvbs_cfg_t cfg = {.fs = 15360000, .ntsc_vsign = 1};
    rate = 30;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--mono")) cfg.mode = CVBS_MODE_MONO;
        else if (!strcmp(argv[i], "--4:3")) wide = 0;
        else if (!strcmp(argv[i], "--no-tnr")) cfg.no_tnr = 1;
        else if (i + 1 == argc) goto usage;
        else if (!strcmp(argv[i], "--canvas")) src = argv[++i];
        else if (!strcmp(argv[i], "--publish")) dst = argv[++i];
        else if (!strcmp(argv[i], "--rate")) cfg.fs = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--deint")) cfg.deint = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--saturation")) cfg.sat_pct = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fps")) rate = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames")) limit = atoi(argv[++i]);
        else goto usage;
    }
    if ((!src && limit) || argc < 2 || argv[1][0] == '-' || (src && dst) || rate < 1 || rate > 120 ||
        limit < 0 || cfg.deint < 0 || cfg.deint > 3 || cfg.sat_pct < 0 || cfg.sat_pct > 200 ||
        (cfg.fs != 15360000 && cfg.fs != 10240000 && cfg.fs != 7680000)) goto usage;
    if (src && access(src, R_OK)) fail(src);
    if (access(argv[1], F_OK) == 0) { fprintf(stderr, "output already exists\n"); return 1; }
    signal(SIGINT, finish);
    signal(SIGTERM, finish);
    odji_canvas_shm_t *out = NULL;
    if (dst) {
        int fd = open(dst, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || ftruncate(fd, sizeof *out)) fail(dst);
        out = mmap(NULL, sizeof *out, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (out == MAP_FAILED) fail("canvas mmap");
        close(fd);
    }
    /* Keep the output name available for retry until the first snapshot is valid. */
    static odji_canvas_shm_t snap;
    if (src && !read_frame(src, &snap)) {
        fprintf(stderr, "missing or incomplete canvas\n");
        return 1;
    }
    avi = fopen(argv[1], "wbx");
    if (!avi) fail(argv[1]);
    header(0);
    if (src) capture(src, limit, &snap);
    else decode(&cfg, out, wide);
    if (out) munmap(out, sizeof *out);
    finalize();
    return frames ? 0 : 1;
usage:
    fprintf(stderr, "video NEW.avi [--canvas OSDR [--fps N] [--frames N] | --publish NEW.shm]\n"
                    "  [--rate 15360000|10240000|7680000] [--deint 0..3] [--mono] [--4:3]\n"
                    "  [--no-tnr] [--saturation 1..200] < signed-phase.s8\n");
    return 2;
}
