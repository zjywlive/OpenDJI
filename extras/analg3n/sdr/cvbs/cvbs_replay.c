/* cvbs_replay.c - host tool: feed a daemon "bbdump" capture (.bbd) through the decoder as the daemon does
 * (1 MiB ring, ~1 ms chunks, marker runs -> holes blank-filled with cvbs_fill_byte()), write fields as PPM.
 *   cvbs_replay in.bbd outdir [-n fields_to_write] [-d deint] [-s first_field_to_write] [-m (mono)] */
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include "cvbs.h"
#ifdef CVBS_PROF
extern double cvbs_prof[8];
#endif

#define RING (1u << 20)
static uint8_t ring[RING];

#define CHUNK 16384u
#define MARK 256u
/* Only the two edge runs can be partial within the current ring. */
static cvbs_span_t holes[RING / MARK + 2];
static unsigned gap_count;

static int marker(uint8_t b) { return b == 0x7f || b == 0x80; }

/* A 255-byte lookahead classifies even a run starting at the last byte
 * of this chunk. Extend a previously classified run across boundaries. */
static int feed(cvbs_view_t *v, const uint8_t *data, size_t n, size_t available, uint8_t fill)
{
    uint64_t base = v->wr;
    v->wr += n;
    int skip = 0;
    while (skip < v->n_holes && holes[skip].e + RING <= v->wr) skip++;
    if (skip) {
        v->n_holes -= skip;
        memmove(holes, holes + skip, v->n_holes * sizeof *holes);
    }
    for (size_t i = 0; i < n;) {
        if (!marker(data[i])) {
            ring[(base + i) & (RING - 1)] = data[i];
            i++;
            continue;
        }
        size_t j = i + 1;
        while (j < available && marker(data[j])) j++;
        int extend = v->n_holes && holes[v->n_holes - 1].e == base + i;
        int gap = extend || j - i >= MARK;
        if (j > n) j = n;
        if (gap) {
            if (!extend) {
                holes[v->n_holes++].s = base + i;
                gap_count++;
            }
            holes[v->n_holes - 1].e = base + j;
        }
        for (; i < j; i++) ring[(base + i) & (RING - 1)] = gap ? fill : data[i];
    }
    return v->n_holes && holes[v->n_holes - 1].e == v->wr;
}

static int ppm(const char *path, const uint32_t *p, int h)
{
    FILE *f = fopen(path, "wbx");
    if (!f) { perror(path); return 0; }
    int ok = fprintf(f, "P6 %d %d 255\n", CVBS_W, h) > 0;
    for (int y = 0; ok && y < h; y++) {
        uint8_t row[CVBS_W * 3];
        for (int x = 0; x < CVBS_W; x++) {
            uint32_t c = *p++;
            row[x*3] = c >> 16;
            row[x*3+1] = c >> 8;
            row[x*3+2] = c;
        }
        ok = fwrite(row, 1, sizeof row, f) == sizeof row;
    }
    if (fclose(f)) ok = 0;
    if (!ok) { fprintf(stderr, "write failed: %s\n", path); unlink(path); }
    return ok;
}

static int number(const char *arg, int max)
{
    char *end;
    errno = 0;
    long n = strtol(arg, &end, 10);
    if (errno || end == arg || *end || n < 0 || n > max) return -1;
    return (int)n;
}

/* 3-thread parallel-for like the daemon's (main + 2 spinning helpers) */
static unsigned g_gen;
static int g_pending;
static cvbs_slice_fn g_fn;
static void *g_ctx;
static int g_n;
static void *helper(void *arg)
{
    int id = (int)(long)arg;
    unsigned seen = 0;
    for (;;) {
        while (__atomic_load_n(&g_gen, __ATOMIC_ACQUIRE) == seen) sched_yield();
        seen = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);
        if (!g_fn) break;
        int a = g_n * id / 3, b = g_n * (id + 1) / 3;
        g_fn(a, b, id, g_ctx);
        __atomic_sub_fetch(&g_pending, 1, __ATOMIC_ACQ_REL);
    }
    return 0;
}
static void parfor3(int n, cvbs_slice_fn fn, void *ctx)
{
    g_fn = fn; g_ctx = ctx; g_n = n;
    __atomic_store_n(&g_pending, 2, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL);
    fn(0, n / 3, 0, ctx);
    while (__atomic_load_n(&g_pending, __ATOMIC_ACQUIRE)) ;
}

static int g_wall;
static double now_s(void) { struct timespec t; clock_gettime(g_wall ? CLOCK_MONOTONIC : CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s in.bbd outdir [-n N] [-s first] [-d deint] [-m] [-t] [-D] [-H] [-N] [-S 0..200]\n", argv[0]); return 1; }
    int nwrite = 8, first = 0, deint = 0, mono = 0, deadline = 0, no_tnr = 0, sat = 0, fp16 = 0;   /* -D: close a field early while the head is in a hole, as the daemon's deadline does */
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) nwrite = number(argv[++i], INT_MAX);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) first = number(argv[++i], INT_MAX);
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) deint = number(argv[++i], 3);
        else if (!strcmp(argv[i], "-m")) mono = 1;
        else if (!strcmp(argv[i], "-N")) no_tnr = 1;
        else if (!strcmp(argv[i], "-H")) fp16 = 1;   /* half-precision render (CPU must have FEAT_FP16) */
        else if (!strcmp(argv[i], "-S") && i + 1 < argc) sat = number(argv[++i], 200);
        else if (!strcmp(argv[i], "-t")) g_wall = 1;
        else if (!strcmp(argv[i], "-D")) deadline = 1;
        else { fprintf(stderr, "invalid or incomplete option: %s\n", argv[i]); return 1; }
        if (nwrite < 0 || first < 0 || deint < 0 || sat < 0) {
            fprintf(stderr, "invalid value for %s: %s\n", argv[i-1], argv[i]);
            return 1;
        }
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    int status = 1, started = 0;
    pthread_t th[2];
    cvbs_t *d = NULL;
    uint32_t h[10];
    if (fread(h, 4, 10, f) != 10 || h[0] != 0x31444242u) {
        fprintf(stderr, "not a BBD1 file\n");
        goto done;
    }
    uint64_t len = h[2] | (uint64_t)h[3] << 32, wr0 = h[4] | (uint64_t)h[5] << 32;
    uint64_t start = 40 + 24ULL * h[6];
    /* The decoder also converts absolute positions to signed sample indices. */
    long end;
    if (!len || len > (1ULL << 32) || wr0 > INT64_MAX - len - RING ||
        start > LONG_MAX || fseek(f, 0, SEEK_END) || (end = ftell(f)) < (long)start ||
        (uint64_t)(end - (long)start) < len || fseek(f, (long)start, SEEK_SET)) {
        fprintf(stderr, "invalid BBD1 length or offset\n");
        goto done;
    }

    d = calloc(1, cvbs_sizeof());
    if (!d) { perror("decoder"); goto done; }
    cvbs_cfg_t cfg = { 15360000u, CVBS_AUTO, mono ? CVBS_MODE_MONO : CVBS_MODE_COLOR, deint, 0, 1, 0, 0, 0, 0 };
    if (g_wall) {                       /* -t: 3 threads, wall-clock timing */
        for (; started < 2; started++) {
            int rc = pthread_create(&th[started], NULL, helper, (void *)(long)(started + 1));
            if (rc) { fprintf(stderr, "thread creation failed: %s\n", strerror(rc)); goto done; }
        }
        cfg.parfor = parfor3;
    }
    cfg.no_tnr = no_tnr;
    cfg.fp16 = fp16;
    cfg.sat_pct = sat;
    cvbs_init(d, &cfg);
    static uint32_t frame[CVBS_W * CVBS_H_MAX * 2];
    cvbs_view_t v = { ring, RING - 1, wr0, wr0, holes, 0 };
    uint8_t data[CHUNK + MARK - 1];
    size_t kept = 0;
    int fields = 0, written = 0, conc_prev = 0, field_rows = 0, n_dl = 0;
    double tdec = 0.0, tfield = 0.0;
    uint32_t err_hist[8] = {0};
    for (uint64_t off = 0; off < len; off += CHUNK) {
        size_t available = len - off < sizeof data ? (size_t)(len - off) : sizeof data;
        size_t n = available < CHUNK ? available : CHUNK;
        if (fread(data + kept, 1, available - kept, f) != available - kept) {
            fprintf(stderr, "short BBD1 read at sample %llu\n", (unsigned long long)(off + kept));
            goto done;
        }
        int head_in_hole = feed(&v, data, n, available, (uint8_t)cvbs_fill_byte(d));
        kept = available - n;
        memmove(data, data + n, kept);
        for (int it = 0; it < 64; it++) {
            cvbs_out_t o;
            if (cvbs_need(d) > v.wr) {
                if (!(deadline && head_in_hole && field_rows > 0)) break;
                cvbs_close_field(d, &o);
                n_dl++;
            } else {
                double t0 = now_s();
                cvbs_step(d, &v, &o);
                tdec += now_s() - t0;
            }
            field_rows = o.field_done ? 0 : (o.rows_to > o.rows_from ? o.rows_to : field_rows);
            err_hist[o.err & 7]++;
            if (o.field_done) {
                const cvbs_stats_t *st = cvbs_stats(d);
                int rows, par;
                const uint32_t *fb = cvbs_field(d, &rows, &par);
                printf("field %3d par %d il %d conc %3d cuts %u L %.3f sync %.1f blank %.1f burst %.2f color %d vfix %u slips %u late %u ms %.3f\n",
                       fields, par, st->interlaced, (int)st->rows_concealed - conc_prev, st->cuts, st->line_len,
                       st->sync_h, st->blank, st->burst, st->color, st->vsync_fix, st->slips, st->late, (tdec - tfield) * 1e3);
                tfield = tdec;
                conc_prev = (int)st->rows_concealed;
                if (fields >= first && written < nwrite) {
                    char field[PATH_MAX], native[PATH_MAX];
                    int a = snprintf(field, sizeof field, "%s/field_%03d_p%d.ppm", argv[2], fields, par);
                    int b = snprintf(native, sizeof native, "%s/native_%03d.ppm", argv[2], fields);
                    if (a < 0 || b < 0 || (size_t)a >= sizeof field || (size_t)b >= sizeof native) {
                        fprintf(stderr, "output path too long\n");
                        goto done;
                    }
                    if (!ppm(field, fb, rows)) goto done;
                    int nr, fh, ff;
                    cvbs_native_geometry(d, &nr, &fh, &ff);
                    cvbs_render_native_rows(d, frame, CVBS_W, 0, nr);
                    if (!ppm(native, frame, nr)) {
                        unlink(field);
                        goto done;
                    }
                    written++;
                }
                fields++;
            }
            if (o.rows_to == o.rows_from && !o.field_done && cvbs_need(d) > v.wr) break;
        }
    }
    const cvbs_stats_t *st = cvbs_stats(d);
    printf("== marker gaps: %u\n", gap_count);
    if (deadline) printf("== deadline closes: %d\n", n_dl);
    printf("== %d fields in %.2f s of signal; decode %.1f ms total, %.2f ms/field; strips %u concealed rows %u (%.1f%%) cuts %u reacq %u slips %u weak %u late %u vfix %u\n",
           fields, len / 15.36e6, tdec * 1e3, fields ? tdec * 1e3 / fields : 0.0, st->strips, st->rows_concealed,
           fields ? 100.0 * st->rows_concealed / (fields * 240.0) : 0.0, st->cuts, st->reacq, st->slips, st->weak, st->late, st->vsync_fix);
#ifdef CVBS_PROF
    printf("== prof ms/field: vsync %.3f measure %.3f fit %.3f load %.3f render %.3f conceal %.3f\n",
           cvbs_prof[0] * 1e3 / fields, cvbs_prof[1] * 1e3 / fields, cvbs_prof[2] * 1e3 / fields,
           cvbs_prof[3] * 1e3 / fields, cvbs_prof[4] * 1e3 / fields, cvbs_prof[5] * 1e3 / fields);
#endif
    printf("== step errs:");
    for (int i = 0; i < 8; i++) printf(" %d:%u", i, err_hist[i]);
    printf("\n");
    status = 0;
done:
    if (started) {
        g_fn = NULL;
        __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < started; i++) {
            int rc = pthread_join(th[i], NULL);
            if (rc) { fprintf(stderr, "thread join failed: %s\n", strerror(rc)); status = 1; }
        }
    }
    free(d);
    fclose(f);
    return status;
}
