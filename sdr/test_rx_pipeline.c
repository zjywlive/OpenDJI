/* No real system calls from the daemon. Feed the existing NTSC test fixture
 * through the same short-read, decode, callback and shared-canvas path. */
#define ODJI_RX_HOST_TEST
#include "s2_sdr_daemon.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static u8 sample[0x180000];
static u32 length, offset, available, header, reads, first_publish;
static u64 clock_us;
static u32 command;
static const char *menu_conf;
static odji_canvas_shm_t canvas;
static char status_text[2048];
static int reject_canvas_close, canvas_renames;
static const char *temperature;

static s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    (void)a0; (void)a3; (void)a4; (void)a5;
    if (nr == SYS_clock_gettime) {
        struct timespec *t = (struct timespec *)a1;
        t->tv_sec = clock_us / 1000000;
        t->tv_nsec = (clock_us % 1000000) * 1000;
        return 0;
    }
    if (nr == SYS_openat) {
        const char *path = (const char *)a1;
        if (strstr(path, "/analog.conf")) return menu_conf ? 42 : -1;
        if (strstr(path, "/thermal_zone0/temp")) return temperature ? 45 : -1;
        if (strstr(path, "/analog.status.tmp")) return 43;
        if (strstr(path, "/sdr-canvas.bin.tmp")) return 44;
        assert(strstr(path, "/sdr-canvas.bin"));
        return -1; /* exercise the atomic fallback */
    }
    if (nr == SYS_write && a0 == 43) {
        assert(a2 < sizeof status_text);
        memcpy(status_text, (const void *)a1, a2);
        status_text[a2] = 0;
        return a2;
    }
    if (nr == SYS_write && a0 == 44) return a2;
    if (nr == SYS_close && a0 == 44) return reject_canvas_close ? -1 : 0;
    if (nr == SYS_close && a0 == 43) return 0;
    if (nr == SYS_renameat) {
        if (strstr((const char *)a3, "/sdr-canvas.bin")) ++canvas_renames;
        else assert(strstr((const char *)a3, "/analog.status"));
        return 0;
    }
    if (nr == SYS_read && (a0 == 42 || a0 == 45)) {
        const char *text = a0 == 42 ? menu_conf : temperature;
        size_t n = strlen(text);
        assert(n <= a2);
        memcpy((void *)a1, text, n);
        return n;
    }
    if (nr == SYS_close && (a0 == 42 || a0 == 45)) return 0;
    assert(nr == SYS_ioctl && a1 == USBDEVFS_BULK);
    struct usbdevfs_bulktransfer *bt = (struct usbdevfs_bulktransfer *)a2;
    if (bt->ep == EP_OUT) {
        const struct odji_req *req = bt->data;
        command = req->cmd;
        assert(command == CMD_IQ_DEMOD_S8 || command == CMD_IQ_CAPTURE);
        header = 1;
        return bt->len;
    }
    if (header) {
        assert(bt->len == sizeof(struct odji_rsp));
        struct odji_rsp *r = bt->data;
        *r = (struct odji_rsp){ODJI_MAGIC, command, 0, length};
        header = 0;
        return bt->len;
    }
    if (g_rx.published && !first_publish) first_publish = offset;
    assert(bt->len <= 65536u && reads++ < 200);
    u32 n = bt->len > 32003u ? 32003u : bt->len;
    if (n > available - offset) n = available - offset;
    memcpy(bt->data, sample + offset, n);
    offset += n;
    clock_us += n / 15u;
    return n;
}

static int replay(int low, u32 bytes)
{
    reset_video();
    clock_us = 1000000;
    available = bytes;
    offset = reads = first_publish = 0;
    g_canvas_shm_mode = 1;
    g_canvas_shm = &canvas;
    g_low_latency = low;
    struct odji_rsp rsp;
    struct video_view v = {5805u, 0u, 4u, -110};
    u32 hsync = 0;
    int locked = 0;
    int rc = receive_phase(10, 0, &rsp, &v, &hsync, &locked);
    if (!rc) {
        assert(locked && hsync && offset == length);
        if (!low) publish_fields(&v, g_demod.synced_fields);
    }
    return rc;
}

/* Keep field timing independent of storage errors. Exercise real serialization
 * and the fallback writer, including errors deferred to close(). */
static void save_status(const char *dir, u32 frame)
{
    write_analog_status(1, -55, frame, 1);
    if (!dir) return;
    char path[1024];
    int length = snprintf(path, sizeof path, "%s/%02u.status", dir, frame);
    assert(length > 0 && (size_t)length < sizeof path);
    FILE *f = fopen(path, "wx");
    assert(f);
    int written = fputs(status_text, f);
    int result = fclose(f);
    assert(written >= 0 && !result);
}

static void test_canvas_outage(const char *dir)
{
    const struct video_view view = {5805, 0, 4, -55};
    reset_video();
    g_canvas_shm_mode = 0;
    clock_us = 1000000;
    reject_canvas_close = 1;
    publish_fields(&view, 1);
    assert(g_rx.fields == 1 && !g_rx.published && !canvas_renames);
    save_status(dir, 1);
    assert(!strstr(status_text, "temp_c="));
    assert(strstr(status_text, "video_live=1\n") && strstr(status_text, "canvas_age_ms=-1\n"));
    reject_canvas_close = 0;
    clock_us += 20000;
    publish_fields(&view, 1);
    assert(g_rx.published == 1 && canvas_renames == 1);
    temperature = "41300\n";
    save_status(dir, 2);
    assert(strstr(status_text, "temp_c=41\n"));
    reject_canvas_close = 1;
    clock_us += 250000;
    publish_fields(&view, 1);
    temperature = "unavailable";
    save_status(dir, 3);
    assert(!strstr(status_text, "temp_c="));
    assert(strstr(status_text, "video_age_ms=0\n") && strstr(status_text, "canvas_age_ms=250\n"));
    assert(strstr(status_text, "video_published=1\n") && strstr(status_text, "synced_fields=3\n"));
    reject_canvas_close = 0;
    clock_us += 20000;
    publish_fields(&view, 1);
    temperature = "40";
    save_status(dir, 4);
    assert(strstr(status_text, "temp_c=40\n"));
    assert(strstr(status_text, "canvas_age_ms=0\n") && strstr(status_text, "max_gap_ms=270\n"));
    assert(g_rx.fields == 4 && g_rx.published == 2 && canvas_renames == 2);
    puts("Canvas close failure, stale publication and recovery: PASS");
}

static void test_strong_signal(void)
{
    const int levels[] = {6553, 6554, 32767};
    int16_t iq[512 * 4] = {0};
    for (unsigned i = 0; i < sizeof levels / sizeof levels[0]; ++i) {
        for (unsigned j = 0; j < 512; j++)
            iq[4*j] = (j & 1) ? levels[i] : -levels[i];
        assert(chain_rms_x10((const u8 *)iq, sizeof iq, 0) == 10u * levels[i]);
        u32 h;
        int ok;
        assert(process_iq_frame((const u8 *)iq, sizeof iq, 0, 0, 0, 0, &h, &ok)
               == phase_rms_to_dbm(10u * levels[i]));
    }
    assert(fast_fm_discrim(65535, -65535, 65535, 65535) == 63);
}

static void test_probe_recovery(void)
{
    reset_video();
    g_rx.lane_valid = g_rx.lane = g_rx.votes = 1;
    length = 4096;
    available = 1024;
    offset = reads = 0;
    assert(probe_pair(10) < 0);
    assert(command == CMD_IQ_CAPTURE && offset == available);
    assert(g_rx.votes == 0 && g_quality0 == -1 && g_quality1 == -1);
    g_rx.votes = 1;
    length = available;
    offset = reads = 0;
    assert(probe_pair(10) == 1);
    assert(!g_rx.votes && !g_demod.seq_valid);
}

/* Replay the identical continuous signal in the daemon's 8/16 ms DMA
 * windows, including a silent first lane and a coherent phase offset. */
static void test_host16(FILE *fixture, int g3, int combine)
{
    rewind(fixture);
    reset_video();
    g_target_g3 = g3;
    g_ant_mode = combine ? ODJI_ANT_MRC : ODJI_ANT_DIV;
    unsigned windows = 0;
    const u32 bytes = analog_iq_bytes();
    for (;;) {
        u32 n = (u32)fread(g_iq_buf, 8u, bytes / 8u, fixture);
        if (!n) break;
        int16_t *p = (int16_t *)g_iq_buf;
        for (u32 j = 0; j < n; j++, p += 4) {
            p[2] = -p[1]; p[3] = p[0];
            if (!combine) p[0] = p[1] = 0;
        }
        u32 h;
        int ok;
        process_iq_frame(g_iq_buf, n * 8, 1, -1, combine, 0, &h, &ok);
        assert(g_rx_lane == (combine ? 2 : 1));
        windows++;
    }
    printf("HOST16 %s %s: %u windows, %u synced fields\n",
           g3 ? "G3" : "N3", combine ? "MRC" : "DIV", windows, g_demod.synced_fields);
    assert(!ferror(fixture) && windows >= 4 && g_demod.synced_fields >= 2);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    test_canvas_outage(argc == 3 ? argv[2] : NULL);
    FILE *fixture = fopen(argv[1], "rb");
    assert(fixture);
    for (int g3 = 0; g3 <= 1; ++g3)
        for (int combine = 0; combine <= 1; ++combine)
            test_host16(fixture, g3, combine);
    fclose(fixture);
    test_strong_signal();
    test_probe_recovery();
    assert(startup_latency(-1) == 0);
    menu_conf = "route=2\nlow_latency=1\r\ngain=0\n";
    assert(startup_latency(-1) == 1 && startup_latency(0) == 0);
    menu_conf = "old_low_latency=1\nlow_latency=10";
    assert(startup_latency(-1) == 0 && startup_latency(1) == 1);
    puts("Strong signal, probe recovery and saved latency: PASS");
    length = (u32)fread(sample, 1, sizeof sample, stdin);
    assert(length > 600000 && length < sizeof sample);
    assert(replay(0, length) == 0);
    u32 count = g_rx.fields;
    assert(count >= 2 && g_rx.published == 1);
    static u32 pixels[CVBS_OUT_W * CVBS_OUT_H_MAX];
    memcpy(pixels, g_demod.fb, sizeof pixels);
    assert(replay(1, length) == 0);
    assert(first_publish > 0 && first_publish < length);
    assert(g_rx.fields == count && g_rx.published == count);
    assert(!memcmp(pixels, g_demod.fb, sizeof pixels));
    assert(canvas.hdr.magic == ODJI_CANVAS_MAGIC && !(canvas.hdr.seq & 1u));
    printf("AP8 pipeline: %u samples, %u fields, NORMAL 1 / LOW %u writes, first at byte %u\n",
           length, count, g_rx.published, first_publish);
    assert(replay(1, 65536) != 0 && !g_rx.published);
    g_target_g3 = 1;
    g_ant_mode = ODJI_ANT_AUTO;
    g_ant_auto_mask = 4;
    resolve_ant();
    auto_receive_tick(1000000);
    auto_receive_tick(1599999);
    assert(g_ant_mask == 4);
    auto_receive_tick(1600000);
    assert(g_ant_mask == 8 && !g_demod_inited);
    odji_rx_field(&g_rx, 2100000, 1);
    auto_receive_tick(2600000);
    assert(g_ant_mask == 8);
    g_route = ODJI_ROUTE_RAW;
    auto_receive_tick(4000000);
    assert(g_ant_mask == 8);
    puts("AUTO selection and short transfer checks: PASS");
    return 0;
}
