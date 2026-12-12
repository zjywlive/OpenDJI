/* Host unit test for mod_sdr_view (header validation + 2x centered blit geometry). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <fcntl.h>

#define ODJI_SDR_VIEW_TEST
#include "sdr_view.c"

static void test_canvas_changes(void)
{
    char shm[] = "/tmp/odji_view_shmXXXXXX";
    char bin[] = "/tmp/odji_view_binXXXXXX";
    char replacement[] = "/tmp/odji_view_nextXXXXXX";
    int b = mkstemp(bin), m = mkstemp(shm), n = mkstemp(replacement);
    assert(b >= 0 && m >= 0 && n >= 0);
    static odji_canvas_shm_t frame, snap;
    sv_canvas_reader_t reader = {0};
    frame.hdr.magic = SV_CANVAS_MAGIC;
    frame.hdr.w = SV_CANVAS_W;
    frame.hdr.h = SV_CANVAS_H;
    frame.hdr.mode = 1;
    frame.pixels[0] = 11;
    assert(pwrite(b, &frame, sizeof frame, 0) == sizeof frame);
    /* Legacy seq zero is a valid first frame. */
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 11);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);

    frame.hdr.reserved[0] = 1;
    frame.hdr.seq = 2;
    frame.pixels[0] = 22;
    assert(pwrite(m, &frame, sizeof frame, 0) == sizeof frame);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 22);
    frame.pixels[0] = 33;
    assert(pwrite(n, &frame, sizeof frame, 0) == sizeof frame);
    assert(rename(replacement, shm) == 0);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 33);

    /* A stopped shm writer leaves its last complete frame behind. */
    frame.pixels[0] = 44;
    assert(pwrite(b, &frame, sizeof frame, 0) == sizeof frame);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 44);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);
    frame.hdr.seq = 3;
    assert(pwrite(n, &frame, sizeof frame, 0) == sizeof frame);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);
    assert(ftruncate(n, 0) == 0);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);
    frame.hdr.seq = 2;
    frame.pixels[0] = 55;
    assert(pwrite(n, &frame, sizeof frame, 0) == sizeof frame);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 55);
    /* Both files remain from an earlier session. Start with the newer one
     * and avoid replaying the other on the next poll. */
    const struct timespec old[2] = {{100, 0}, {100, 0}};
    const struct timespec newer[2] = {{200, 0}, {200, 0}};
    assert(futimens(n, old) == 0 && futimens(b, newer) == 0);
    reader = (sv_canvas_reader_t){0};
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 44);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);
    /* A producer restart may reuse both the inode and the sequence. */
    frame.pixels[0] = 66;
    assert(pwrite(b, &frame, sizeof frame, 0) == sizeof frame);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == 0 && snap.pixels[0] == 66);
    /* A newer, unrenderable mode must not consume the valid .bin update. */
    frame.hdr.mode = 3;
    frame.pixels[0] = 77;
    assert(pwrite(n, &frame, sizeof frame, 0) == sizeof frame);
    assert(futimens(b, old) == 0 && futimens(n, newer) == 0);
    reader = (sv_canvas_reader_t){0};
    int fallback = sv_read_canvas(&reader, shm, bin, &snap);
    uint32_t pixel = snap.pixels[0];
    int repeat = sv_read_canvas(&reader, shm, bin, &snap);
    assert(unlink(shm) == 0 && unlink(bin) == 0);
    assert(fallback == 0 && pixel == 66);
    assert(repeat == -1);
    assert(sv_read_canvas(&reader, shm, bin, &snap) == -1);
    close(m);
    close(b);
    close(n);
}

int main(void)
{
    test_canvas_changes();
    sv_canvas_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = SV_CANVAS_MAGIC;
    h.w = SV_CANVAS_W;
    h.h = SV_CANVAS_H;
    h.mode = 1;
    size_t full_sz = sizeof(h) + (size_t)SV_CANVAS_W * SV_CANVAS_H * 4u;
    assert(sv_validate_canvas(&h, full_sz) == 1);
    assert(sv_validate_canvas(&h, full_sz - 4) == 0);
    h.mode = 0; /* digital suppresses the overlay */
    assert(sv_validate_canvas(&h, full_sz) == 1);
    h.mode = 2; /* scanning */
    assert(sv_validate_canvas(&h, full_sz) == 1);
    h.mode = 3;
    assert(sv_validate_canvas(&h, full_sz) == 0);
    h.mode = 1;
    h.magic = 0x12345678u;
    assert(sv_validate_canvas(&h, full_sz) == 0);

    uint32_t *fb = calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    uint32_t *src = calloc((size_t)SV_CANVAS_W * SV_CANVAS_H, 4u);
    assert(fb && src);
    src[0] = 0xff112233u;
    src[SV_CANVAS_W * SV_CANVAS_H - 1] = 0xffaabbccu;

    sv_blit_2x_centered(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    /* Centered 1280x720 starts at (320, 180) */
    assert(fb[178 * SV_FRAME_W + 320] == 0xff2fd3c8u); /* top border */
    assert(fb[180 * SV_FRAME_W + 320] == 0xff112233u); /* top-left 2x2 block */
    assert(fb[180 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 320] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[899 * SV_FRAME_W + 1599] == 0xffaabbccu); /* bottom-right pixel */
    assert(fb[0] == 0u); /* outside area untouched */

    /* --- canvas seqlock reader (producer writes in place) --- */
    {
        char path[] = "/tmp/odji_canvas_testXXXXXX";
        int fd = mkstemp(path);
        assert(fd >= 0);
        unlink(path);

        static sv_canvas_hdr_t hdr;
        static uint32_t px[SV_CANVAS_W * SV_CANVAS_H];
        static uint8_t buf[sizeof(sv_canvas_hdr_t) + sizeof(uint32_t) * SV_CANVAS_W * SV_CANVAS_H];

        memset(&hdr, 0, sizeof hdr);
        hdr.magic = SV_CANVAS_MAGIC;
        hdr.w = SV_CANVAS_W;
        hdr.h = SV_CANVAS_H;
        hdr.mode = 1;
        hdr.seq = 2;
        hdr.reserved[0] = 1;              /* seqlock protocol */
        for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) px[i] = 0xff000000u | (uint32_t)i;

        assert(ftruncate(fd, (off_t)sizeof buf) == 0);
        assert(pwrite(fd, &hdr, sizeof hdr, 0) == (ssize_t)sizeof hdr);
        assert(pwrite(fd, px, sizeof px, (off_t)sizeof hdr) == (ssize_t)sizeof px);

        assert(sv_read_canvas_fd(fd, buf, sizeof buf) == 0);
        assert(((sv_canvas_hdr_t *)buf)->seq == 2);
        assert(((uint32_t *)(buf + sizeof hdr))[123] == (0xff000000u | 123u));

        /* odd seq = writer active -> reject */
        hdr.seq = 3;
        assert(pwrite(fd, &hdr, sizeof hdr, 0) == (ssize_t)sizeof hdr);
        assert(sv_read_canvas_fd(fd, buf, sizeof buf) == -1);

        /* legacy producer (reserved[0] != 1) may carry any seq */
        hdr.reserved[0] = 0;
        hdr.seq = 7;
        assert(pwrite(fd, &hdr, sizeof hdr, 0) == (ssize_t)sizeof hdr);
        assert(sv_read_canvas_fd(fd, buf, sizeof buf) == 0);

        close(fd);
    }

    free(src);
    free(fb);

    /* --- surface snapshot comparison (DVR/gallery dmabuf churn) --- */
    {
        uint32_t *a[3] = { (uint32_t *)0x1000, (uint32_t *)0x2000, (uint32_t *)0x3000 };
        uint32_t *b[3] = { (uint32_t *)0x1000, (uint32_t *)0x2000, (uint32_t *)0x3000 };
        assert(sv_surfaces_differ(a, 3, b, 3) == 0);
        b[1] = (uint32_t *)0x4000;
        assert(sv_surfaces_differ(a, 3, b, 3) == 1);
        assert(sv_surfaces_differ(a, 3, b, 2) == 1);
        assert(sv_surfaces_differ(a, 0, b, 0) == 0);
    }

    /* --- shared-memory canvas seqlock (POC 1.6) --- */
    {
        static odji_canvas_shm_t shm;
        memset(&shm, 0, sizeof shm);

        odji_canvas_shm_t snap;
        /* idle: seq 0 (even) but magic unset -> reader still accepts the frame
         * snap; the validator (magic/w/h) is sv_validate_canvas's job. */
        uint32_t px[ODJI_CANVAS_PIXELS];
        memset(px, 0x11, sizeof px);
        odji_canvas_shm_publish(&shm, 1u, 5805u, -42, 0x08u, 99u, px);
        assert(odji_canvas_shm_read(&shm, &snap, 3) == 0);
        assert(snap.hdr.magic == ODJI_CANVAS_MAGIC);
        assert(snap.hdr.mode == 1u && snap.hdr.freq_mhz == 5805u);
        assert(snap.hdr.signal_db == -42 && snap.hdr.ant_sel == 0x08u);
        assert(snap.hdr.seq % 2u == 0u);
        assert(snap.pixels[0] == px[0] && snap.pixels[ODJI_CANVAS_PIXELS - 1] == px[ODJI_CANVAS_PIXELS - 1]);

        /* second publish replaces the frame and keeps evens monotonic */
        memset(px, 0x22, sizeof px);
        uint32_t first_seq = shm.hdr.seq;
        odji_canvas_shm_publish(&shm, 1u, 5866u, -51, 0x04u, 80u, px);
        assert(shm.hdr.seq > first_seq);
        assert(odji_canvas_shm_read(&shm, &snap, 3) == 0);
        assert(snap.hdr.freq_mhz == 5866u && snap.pixels[5] == 0x22222222u);

        /* torn frame: writer left seq odd -> reader must refuse */
        shm.hdr.seq |= 1u;
        assert(odji_canvas_shm_read(&shm, &snap, 3) == -1);

        /* legacy compatibility: reserved[0]=0 means the old atomic-rename .bin
         * producer. Both formats must share the same header layout. */
        _Static_assert(sizeof(sv_canvas_hdr_t) == sizeof(odji_canvas_hdr_t),
                       "hdr layouts diverged");
    }

    printf("sdr-view host test: PASS\n");
    return 0;
}
