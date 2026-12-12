/*
 * mod_sdr_view — Companion live RF Spectrum / Waterfall / Analog Video overlay
 * and hardware button launcher for ODJI Analog SDR on DJI Goggles N3.
 *
 * Works alongside mod_analog_menu.so and mod_display_hook.so with ZERO hook
 * collision:
 *   - NEVER overwrites odji_display_hook_set_pre_push (reserved for analog-menu).
 *   - Discovers exact 1920x1080 ARGB8888 dmabuf surfaces via /proc/self/maps
 *     (same safety check as analog-menu v0.3.0) and blits sdr-canvas.shm or sdr-canvas.bin
 *     (640x360 live RF spectrum + waterfall + Raceband scanner + FM baseband scope
 *     produced by s2_sdr_daemon) when ANALOG/SCAN mode is active and analog-on is absent.
 *   - Restores original pixels cleanly whenever switching back to DIGITAL mode
 *     or when analog-on opens.
 *   - Reads raw /dev/input/event0 & event3 for a hardware long-press BACK (>1.2 s)
 *     shortcut that toggles /data/local/tmp/odji/analog-on directly from the goggles.
 *
 * License: MIT. Original code for OpenDJI.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <dlfcn.h>

#include "../../api.h"
#include "../../../sdr/canvas_shm.h"

#define SV_FRAME_W      1920
#define SV_FRAME_H      1080
#define SV_FRAME_BYTES  ((size_t)SV_FRAME_W * SV_FRAME_H * 4u)
#define SV_MAX_SURF     8

#define SV_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define SV_CANVAS_W     640u
#define SV_CANVAS_H     360u

#define SV_DIR          "/data/local/tmp/odji"
#define SV_CANVAS_PATH  SV_DIR "/sdr-canvas.bin"
#define SV_CANVAS_SHM   SV_DIR "/sdr-canvas.shm"
#define SV_ANALOG_ON    SV_DIR "/analog-on"
#define SV_DISABLE_FLAG SV_DIR "/sdr-view-off"
#define SV_LOG_PATH     SV_DIR "/sdr-view.log"

typedef odji_canvas_hdr_t sv_canvas_hdr_t;

/* Pure 2x centered upscale blit (640x360 -> 1280x720 at x=320, y=180) into 1920x1080 ARGB.
 * Also exported for host unit testing. */
void sv_blit_2x_centered(uint32_t *dst_fb, int dst_w, int dst_h,
                         const uint32_t *src_px, int src_w, int src_h)
{
    if (!dst_fb || !src_px || dst_w < src_w * 2 || dst_h < src_h * 2) return;
    int ox = (dst_w - src_w * 2) / 2;
    int oy = (dst_h - src_h * 2) / 2;
    /* Thin 2 px cyan accent frame around the 1280x720 live RF view */
    uint32_t border = 0xff2fd3c8u;
    if (ox >= 2 && oy >= 2) {
        for (int x = ox - 2; x < ox + src_w * 2 + 2; x++) {
            dst_fb[(oy - 2) * dst_w + x] = border;
            dst_fb[(oy - 1) * dst_w + x] = border;
            dst_fb[(oy + src_h * 2) * dst_w + x] = border;
            dst_fb[(oy + src_h * 2 + 1) * dst_w + x] = border;
        }
        for (int y = oy; y < oy + src_h * 2; y++) {
            dst_fb[y * dst_w + (ox - 2)] = border;
            dst_fb[y * dst_w + (ox - 1)] = border;
            dst_fb[y * dst_w + (ox + src_w * 2)] = border;
            dst_fb[y * dst_w + (ox + src_w * 2 + 1)] = border;
        }
    }
    /* Four scalar stores per source pixel beat every "clever" variant measured
     * on the host (row-expand+memcpy and 64-bit-pair stores were both slower at
     * the -O2 the mod is built with).  The compiler already vectorises this. */
    for (int y = 0; y < src_h; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)src_w;
        uint32_t *d0 = dst_fb + (size_t)(oy + y * 2) * (size_t)dst_w + ox;
        uint32_t *d1 = d0 + dst_w;
        for (int x = 0; x < src_w; x++) {
            uint32_t p = srow[x];
            d0[x * 2]     = p;
            d0[x * 2 + 1] = p;
            d1[x * 2]     = p;
            d1[x * 2 + 1] = p;
        }
    }
}

int sv_validate_canvas(const sv_canvas_hdr_t *h, size_t file_size)
{
    if (!h || h->magic != SV_CANVAS_MAGIC) return 0;
    if (h->w != SV_CANVAS_W || h->h != SV_CANVAS_H) return 0;
    if (h->mode > 2u) return 0; /* digital, analog or scanning */
    size_t need = sizeof(*h) + (size_t)h->w * (size_t)h->h * 4u;
    return file_size >= need ? 1 : 0;
}

/* Read one complete canvas through the seqlock protocol.  Split out so the host
 * test can drive it with a temp fd.  dst must be at least `need` bytes. */
static int sv_read_canvas_fd(int fd, void *dstbuf, size_t need)
{
    int ok = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        sv_canvas_hdr_t h0;
        if (pread(fd, &h0, sizeof h0, 0) != (ssize_t)sizeof h0) break;
        /* Legacy atomic-rename .bin files may carry odd sequence numbers. */
        if (h0.reserved[0] == 1u && (h0.seq & 1u)) continue;
        size_t got = 0;
        uint8_t *dst = (uint8_t *)dstbuf;
        while (got < need) {
            ssize_t n = pread(fd, dst + got, need - got, (off_t)got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (got != need) break;
        if (memcmp(dstbuf, &h0, sizeof h0) != 0) continue;
        if (h0.reserved[0] != 1u) return 0;
        sv_canvas_hdr_t h1;
        if (pread(fd, &h1, sizeof h1, 0) != (ssize_t)sizeof h1) break;
        if (memcmp(&h1, &h0, sizeof h0) != 0) continue;  /* torn */
        ok = 0;
        break;
    }
    return ok;
}

typedef struct {
    dev_t dev;
    ino_t ino;
    struct timespec modified;
    uint32_t seq;
    int valid;
} sv_frame_id_t;

typedef struct {
    sv_frame_id_t shm, bin;
} sv_canvas_reader_t;

/* Re-open both names so rename, late startup and switching producers work.
 * A mapped file can SIGBUS if truncated even immediately after fstat. Use
 * bounded pread for both formats, copying pixels only for a changed frame. */
static int sv_open_changed(const char *path, int shm, sv_frame_id_t *last,
                           sv_frame_id_t *next)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    struct stat st;
    sv_canvas_hdr_t h;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(odji_canvas_shm_t) ||
        (shm && st.st_size != (off_t)sizeof(odji_canvas_shm_t))) {
        last->valid = 0;
        if (fd >= 0) close(fd);
        return -1;
    }
#ifdef __APPLE__
    struct timespec modified = st.st_mtimespec;
#else
    struct timespec modified = st.st_mtim;
#endif
    if (pread(fd, &h, sizeof h, 0) != sizeof h ||
        !sv_validate_canvas(&h, sizeof(odji_canvas_shm_t)) ||
        (shm && h.reserved[0] != 1u) ||
        (h.reserved[0] == 1u && (h.seq & 1u)) ||
        (last->valid && last->dev == st.st_dev && last->ino == st.st_ino &&
         last->seq == h.seq && last->modified.tv_sec == modified.tv_sec &&
         last->modified.tv_nsec == modified.tv_nsec)) {
        close(fd);
        return -1;
    }
    *next = (sv_frame_id_t){st.st_dev, st.st_ino, modified, h.seq, 1};
    return fd;
}

static int sv_read_canvas(sv_canvas_reader_t *reader, const char *shm,
                          const char *bin, odji_canvas_shm_t *dst)
{
    sv_frame_id_t m, b;
    int mf = sv_open_changed(shm, 1, &reader->shm, &m);
    int bf = sv_open_changed(bin, 0, &reader->bin, &b);
    if (mf < 0 && bf < 0) return -1;
    /* On startup both paths can contain a frame. Remember both so the
     * inactive one cannot replay its old frame on the following tick. */
    int use_shm = bf < 0 || (mf >= 0 &&
        (m.modified.tv_sec > b.modified.tv_sec ||
         (m.modified.tv_sec == b.modified.tv_sec && m.modified.tv_nsec >= b.modified.tv_nsec)));
    int r = sv_read_canvas_fd(use_shm ? mf : bf, dst, sizeof *dst);
    if (mf >= 0) close(mf);
    if (bf >= 0) close(bf);
    if (r || !sv_validate_canvas(&dst->hdr, sizeof *dst) ||
        (use_shm && dst->hdr.reserved[0] != 1u)) return -1;
    if (mf >= 0) reader->shm = m;
    if (bf >= 0) reader->bin = b;
    (use_shm ? &reader->shm : &reader->bin)->seq = dst->hdr.seq;
    return 0;
}

/* True when two surface snapshots describe a different set of mappings.
 * The DVR/gallery player creates and destroys 1920x1080 dmabufs, so a pointer
 * cached while it was open can be unmapped when it closes.  Re-scan on a
 * timer and drop the frame whose snapshot just changed instead of blitting
 * through a pointer that may already be gone. */
int sv_surfaces_differ(uint32_t **a, int na, uint32_t **b, int nb)
{
    if (na != nb) return 1;
    for (int i = 0; i < na; i++)
        if (a[i] != b[i]) return 1;
    return 0;
}


#ifndef ODJI_SDR_VIEW_TEST

static volatile int g_run = 0;
static pthread_t g_worker;
static uint32_t *g_surfs[SV_MAX_SURF];
static int g_nsurf = 0;
static int (*g_repush)(void) = NULL;

static odji_canvas_shm_t g_canvas;

static void sv_log(const char *fmt, ...)
{
    FILE *f = fopen(SV_LOG_PATH, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[sdr-view] ");
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static long sv_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int sv_file_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

/* Discover exact 1920x1080 rw-s dmabuf mappings (matches analog-menu v0.3.0 safety rule) */
static int sv_find_surfaces(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    g_nsurf = 0;
    char line[512];
    while (fgets(line, sizeof line, f) && g_nsurf < SV_MAX_SURF) {
        if (!strstr(line, "dmabuf") && !strstr(line, "ion") && !strstr(line, "gralloc"))
            continue;
        unsigned long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
        if (perms[0] != 'r' || perms[1] != 'w') continue;
        size_t sz = (size_t)(hi - lo);
        if (sz != SV_FRAME_BYTES) continue; /* exact 1920x1080x4 only! */
        g_surfs[g_nsurf++] = (uint32_t *)(uintptr_t)lo;
    }
    fclose(f);
    return g_nsurf;
}

/* Minimal raw Linux input_event struct for long-press BACK (>1.2 s) toggle of analog-on */
struct sv_input_event {
    long tv_sec;
    long tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

static void sv_poll_back_longpress(int *fds, int nfds, long *down_ms, int *triggered)
{
    for (int i = 0; i < nfds; i++) {
        if (fds[i] < 0) continue;
        struct sv_input_event ev;
        while (read(fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != 1u) continue; /* EV_KEY */
            /* N3 BACK button reports KEY_ESC (1) or KEY_BACK (158) */
            if (ev.code == 1u || ev.code == 158u) {
                if (ev.value == 1) {
                    *down_ms = sv_now_ms();
                    *triggered = 0;
                } else if (ev.value == 0) {
                    *down_ms = 0;
                    *triggered = 0;
                }
            }
        }
    }
    if (*down_ms > 0 && !*triggered && (sv_now_ms() - *down_ms) >= 1200L) {
        *triggered = 1;
        if (sv_file_exists(SV_ANALOG_ON)) {
            unlink(SV_ANALOG_ON);
            sv_log("long-press BACK -> closed analog-on");
        } else {
            int fd = open(SV_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) close(fd);
            sv_log("long-press BACK -> opened analog-on");
        }
    }
}

static void *sv_worker_main(void *arg)
{
    (void)arg;
    sleep(3); /* allow dji_glasses + display-hook to settle */
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    int ns = sv_find_surfaces();
    sv_log("online: surfaces=%d repush=%p", ns, (void *)g_repush);

    int evfds[2];
    evfds[0] = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    evfds[1] = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
    long back_down = 0;
    int back_trig = 0;
    sv_canvas_reader_t reader = {0};
    long last_scan = sv_now_ms();

    while (g_run) {
        sv_poll_back_longpress(evfds, 2, &back_down, &back_trig);

        if (sv_file_exists(SV_DISABLE_FLAG) || sv_file_exists(SV_ANALOG_ON) ||
            sv_file_exists(SV_DIR "/video-on")) {
            reader = (sv_canvas_reader_t){0};
            usleep(60000);
            continue;
        }
        /* The stock UI, the DVR player and the gallery all map and unmap
         * 1920x1080 dmabufs.  Re-scan even while a set is cached (the old
         * code only scanned when none were found), and skip the tick where
         * the set changed so a pointer the media player just unmapped is
         * never used. */
        long now = sv_now_ms();
        if (now - last_scan >= 2000L) {
            uint32_t *before[SV_MAX_SURF];
            int before_n = g_nsurf;
            for (int i = 0; i < before_n; i++) before[i] = g_surfs[i];
            sv_find_surfaces();
            last_scan = now;
            if (sv_surfaces_differ(before, before_n, g_surfs, g_nsurf)) {
                reader = (sv_canvas_reader_t){0};
                usleep(50000);
                continue;
            }
        }
        if (g_nsurf > 0 && sv_read_canvas(&reader, SV_CANVAS_SHM, SV_CANVAS_PATH, &g_canvas) == 0) {
            if (g_canvas.hdr.mode == 1u || g_canvas.hdr.mode == 2u) {
                for (int i = 0; i < g_nsurf; i++) {
                    sv_blit_2x_centered(g_surfs[i], SV_FRAME_W, SV_FRAME_H,
                                        g_canvas.pixels, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
                }
                if (g_repush) g_repush();
            }
        }
        usleep(16000); /* Poll at roughly 60 Hz. */
    }
    if (evfds[0] >= 0) close(evfds[0]);
    if (evfds[1] >= 0) close(evfds[1]);
    return NULL;
}

static int sv_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static int sv_init(void)
{
    if (!sv_is_ui()) return 0;
    g_run = 1;
    if (pthread_create(&g_worker, NULL, sv_worker_main, NULL) != 0) {
        g_run = 0;
        return -1;
    }
    return 0;
}

static void sv_exit(void)
{
    if (g_run) {
        g_run = 0;
        pthread_join(g_worker, NULL);
    }
}

static const odji_mod_t g_mod = {
    .name        = "sdr-view",
    .version     = "0.2.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init        = sv_init,
    .exit        = sv_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &g_mod;
}

#endif /* ODJI_SDR_VIEW_TEST */
