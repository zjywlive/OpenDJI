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

int main(void)
{
    sv_canvas_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = SV_CANVAS_MAGIC;
    h.w = SV_CANVAS_W;
    h.h = SV_CANVAS_H;
    h.mode = 1;
    size_t full_sz = sizeof(h) + (size_t)SV_CANVAS_W * SV_CANVAS_H * 4u;
    assert(sv_validate_canvas(&h, full_sz) == 1);
    assert(sv_validate_canvas(&h, full_sz - 4) == 0);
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
         * producer; odji_canvas_shm_read is only used on the shm path, but the
         * layout must stay identical to what sv_validate_canvas checks. */
        _Static_assert(sizeof(sv_canvas_hdr_t) == sizeof(odji_canvas_hdr_t),
                       "hdr layouts diverged");
    }

    printf("sdr-view host test: PASS\n");
    return 0;
}
