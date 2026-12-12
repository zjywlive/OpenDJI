/*
 * canvas_shm.h — shared seqlock canvas for the SDR daemon and mod_sdr_view.
 *
 * Replaces the per-field 921 KB file round-trip (three pwrites on the daemon,
 * a 921 KB pread at 60 Hz in the mod) with one mmap'd fixed-size region:
 * after setup, a publish is plain memory stores and a read is plain memory
 * loads — zero syscalls per field on either side.
 *
 * Layout-compatible with the sdr-canvas.bin "OSDR" header; the seqlock
 * protocol (reserved[0] = 1, odd seq = writer active) is the one
 * sv_read_canvas_fd already speaks. The file path got its memory ordering
 * from the pwrite syscall boundaries; in shared memory the seqlock needs
 * explicit fences, so publish/read use __atomic_thread_fence(RELEASE/ACQUIRE)
 * around the payload (aarch64: dmb ish).
 *
 * Freestanding by design: no includes, no libc — the daemon builds with
 * -nostdinc/-nostdlib and the mod with bionic. Only compiler-provided
 * __atomic builtins are used.
 */
#ifndef ODJI_CANVAS_SHM_H
#define ODJI_CANVAS_SHM_H

typedef unsigned int  odji_u32;
typedef int           odji_i32;

#define ODJI_CANVAS_W 640u
#define ODJI_CANVAS_H 360u
#define ODJI_CANVAS_PIXELS (ODJI_CANVAS_W * ODJI_CANVAS_H)

typedef struct {
    odji_u32 magic;
    odji_u32 w;
    odji_u32 h;
    odji_u32 seq;
    odji_u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    odji_u32 freq_mhz;
    odji_i32 signal_db;
    odji_u32 ant_sel;
    odji_u32 hsync_score;
    odji_u32 reserved[7];
} odji_canvas_hdr_t;

typedef struct {
    odji_canvas_hdr_t hdr;
    odji_u32 pixels[ODJI_CANVAS_PIXELS];
} odji_canvas_shm_t;

_Static_assert(sizeof(odji_canvas_hdr_t) == 64, "canvas header must stay 64 B");
_Static_assert(sizeof(odji_canvas_shm_t) == 64u + ODJI_CANVAS_PIXELS * 4u,
               "canvas shm size drifted");

#define ODJI_CANVAS_MAGIC 0x5244534fu /* "OSDR" */

/* Publish one frame. Fields are written while seq is odd (reader retries),
 * pixels between the odd and even stores, and the even store is the release
 * that makes the whole frame visible. */
static inline void odji_canvas_shm_publish(volatile odji_canvas_shm_t *c,
                                           odji_u32 mode, odji_u32 freq_mhz,
                                           odji_i32 signal_db, odji_u32 ant_sel,
                                           odji_u32 hsync_score,
                                           const odji_u32 *pixels)
{
    odji_u32 seq = c->hdr.seq;
    seq = (seq | 1u) + 1u;          /* next even value, monotonically growing */

    /* The header values belong to the same generation as the pixels. */
    __atomic_store_n(&c->hdr.seq, seq | 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    c->hdr.magic = ODJI_CANVAS_MAGIC;
    c->hdr.w = ODJI_CANVAS_W;
    c->hdr.h = ODJI_CANVAS_H;
    c->hdr.mode = mode;
    c->hdr.freq_mhz = freq_mhz;
    c->hdr.signal_db = signal_db;
    c->hdr.ant_sel = ant_sel;
    c->hdr.hsync_score = hsync_score;
    c->hdr.reserved[0] = 1u;

    for (odji_u32 i = 0; i < ODJI_CANVAS_PIXELS; i++) {
        c->pixels[i] = pixels[i];
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c->hdr.seq, seq, __ATOMIC_RELEASE);
}

/* Snap one complete frame.  Returns 0 on a consistent frame, -1 if it could
 * not within `attempts` tries (writer mid-publish).  dst is a plain (RAM)
 * struct: the mod/daemon render side keeps its own copy. */
static inline int odji_canvas_shm_read(volatile const odji_canvas_shm_t *c,
                                       odji_canvas_shm_t *dst, int attempts)
{
    for (int a = 0; a < attempts; a++) {
        odji_u32 s0 = __atomic_load_n(&c->hdr.seq, __ATOMIC_ACQUIRE);
        if ((s0 & 1u) != 0u) continue;               /* writer active */

        odji_canvas_hdr_t h0 = c->hdr;               /* fields + seq, one snap */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (odji_u32 i = 0; i < ODJI_CANVAS_PIXELS; i++) {
            dst->pixels[i] = c->pixels[i];
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        odji_u32 s1 = __atomic_load_n(&c->hdr.seq, __ATOMIC_ACQUIRE);
        if (s1 != s0 || (s1 & 1u) != 0u) continue;   /* torn or new frame */

        dst->hdr = h0;
        return 0;
    }
    return -1;
}

#endif /* ODJI_CANVAS_SHM_H */
