/*
 * s2_sdr_daemon.c — Freestanding aarch64 Sparrow2 Internal SDR Engine for DJI Goggles N3.
 *
 * Runs natively on N3 E3T Linux (ARM64 Cortex-A53, zero libc/libusb dependencies).
 * Bridges Sparrow2 USB 3.0 SuperSpeed (2ca3:1020 iface 10 / usb0bulk10, ep 0x0b/0x8b)
 * to the ODJI UI ecosystem:
 *   - /data/local/tmp/odji/menu.cmd       (native "ODJI" sidebar entry via mod_menu_inject)
 *   - /data/local/tmp/odji/analog.cmd     (mode/channel/scan/antenna/gain/capture from analog-menu)
 *   - /data/local/tmp/odji/analog.status  (atomic status: signal_db, scan_mask[88b], temp_c, frames, die)
 *   - /data/local/tmp/odji/scan-results.txt (per-channel live RF RSSI/peak table)
 *   - /data/local/tmp/odji/sdr-canvas.bin (640x360 ARGB live RF spectrum + waterfall + scanner + FM scope)
 *
 * Strictly receive-only on own hardware. Instant <100 ms DIGITAL <-> ANALOG switching
 * without rebooting Sparrow2 (toggles L1C BW 20/10 MHz + scan slots).
 *
 * Build:
 *   clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra \
 *     -ffreestanding -fno-stack-protector -nostdlib -fno-builtin -static \
 *     -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 \
 *     -o s2_sdr_daemon s2_sdr_daemon.c fm_cvbs_demod.c analog_routes.c
 */

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef short              s16;
typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      size_t;
#define NULL ((void *)0)

#include "fm_cvbs_demod.h"
#include "analog_routes.h"
#include "iq_wrap.h"
#include "receiver_policy.h"

/* ---- Linux aarch64 syscall numbers ---- */
#define SYS_unlinkat      35
#define SYS_openat        56
#define SYS_close         57
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_ioctl         29
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define SYS_renameat      38
#define SYS_mkdirat       34
#define SYS_mmap          222
#define SYS_munmap        215
#define SYS_ftruncate     46
#define SYS_pwrite64      68
#define SYS_exit_group    94

#define AT_FDCWD          (-100)
#define O_RDONLY          0
#define O_WRONLY          1
#define O_RDWR            2
#define O_CREAT           0100
#define O_TRUNC           01000
#define O_DIRECTORY       040000
#define PROT_READ         1
#define PROT_WRITE        2
#define MAP_SHARED        1
#define CLOCK_MONOTONIC   1

/* usbfs ioctls */
#define USBDEVFS_BULK             0xc0185502UL
#define USBDEVFS_CLAIMINTERFACE   0x8004550fUL
#define USBDEVFS_RELEASEINTERFACE 0x80045510UL

struct usbdevfs_bulktransfer {
    u32 ep;
    u32 len;
    u32 timeout;
    u32 _pad;
    void *data;
};

struct timespec {
    s64 tv_sec;
    s64 tv_nsec;
};

struct linux_dirent64 {
    u64 d_ino;
    s64 d_off;
    u16 d_reclen;
    u8  d_type;
    char d_name[];
};

/* ---- ODJI Sparrow2 USB 3.0 protocol ---- */
#define VID_DJI          0x2ca3u
#define PID_SPARROW2     0x1020u
#define IFACE_BULK10     10u
#define EP_OUT           0x0bu
#define EP_IN            0x8bu

#define ODJI_MAGIC       0x494a444fu
#define CMD_PING         1u
#define CMD_R32          2u
#define CMD_W32          3u
#define CMD_READ_MEM     4u
#define CMD_IQ_CAPTURE   5u
#define CMD_BENCH_TX     6u
#define CMD_IQ_ARM_ONLY  7u
#define CMD_W32_BATCH    8u
#define CMD_TUNE_5G      9u
#define CMD_SET_BW       10u
#define CMD_SCAN_CH      11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u
#define CMD_RESTORE_DIGITAL  14u
#define CMD_IQ_DEMOD_S8      15u
#define CMD_SET_BW_EX        16u
#define BW_EX_MAGIC          0x0D1B0003u
#define CMD_SEARCH_HOLD      17u
#define CMD_SET_GAIN         18u

struct __attribute__((packed)) odji_req {
    u32 magic, cmd, a0, a1, a2, a3;
};
struct __attribute__((packed)) odji_rsp {
    u32 magic, cmd, status, len;
};

/* ---- IPC file paths (100% compatible with analog-menu v0.3.0 & menu-inject) ---- */
#define ODJI_DEFAULT_DIR "/data/local/tmp/odji"
#define ODJI_DIR_MAX     192u

static char g_odji_dir[ODJI_DIR_MAX] = ODJI_DEFAULT_DIR;

/* Shared live canvas header (read by mods/mods/sdr-view/mod_sdr_view.so) */
#define SDR_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define CANVAS_W         640u
#define CANVAS_H         360u

struct sdr_canvas_hdr {
    u32 magic;
    u32 w;
    u32 h;
    u32 seq;
    u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    u32 freq_mhz;
    s32 signal_db;
    u32 ant_sel;     /* 0=AUTO, 1=ANT2, 2=ANT3 */
    u32 hsync_score; /* 0..100 analog video sync confidence */
    u32 reserved[7];
};

/* ---- Syscall wrappers ---- */
#ifdef ODJI_RX_HOST_TEST
static s64 sc6(u64, u64, u64, u64, u64, u64, u64);
#else
static inline s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 __asm__("x8") = nr;
    register u64 x0 __asm__("x0") = a0;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    register u64 x4 __asm__("x4") = a4;
    register u64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (s64)x0;
}

#endif

static s64 sys_open(const char *p, int f, int m) { return sc6(SYS_openat, (u64)AT_FDCWD, (u64)p, (u64)f, (u64)m, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, (u64)fd, 0, 0, 0, 0, 0); }
static s64 sys_read(int fd, void *b, size_t n) { return sc6(SYS_read, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_write(int fd, const void *b, size_t n) { return sc6(SYS_write, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *a) { return sc6(SYS_ioctl, (u64)fd, req, (u64)a, 0, 0, 0); }
static s64 sys_getdents64(int fd, void *b, size_t n) { return sc6(SYS_getdents64, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_rename(const char *o, const char *n) { return sc6(SYS_renameat, (u64)AT_FDCWD, (u64)o, (u64)AT_FDCWD, (u64)n, 0, 0); }
static s64 sys_unlink(const char *p) { return sc6(SYS_unlinkat, (u64)AT_FDCWD, (u64)p, 0, 0, 0, 0); }
static s64 sys_mkdir(const char *p, int m) { return sc6(SYS_mkdirat, (u64)AT_FDCWD, (u64)p, (u64)m, 0, 0, 0); }
static s64 sys_ftruncate(int fd, s64 len) { return sc6(SYS_ftruncate, (u64)fd, (u64)len, 0, 0, 0, 0); }
static s64 sys_pwrite(int fd, const void *b, size_t n, s64 off) { return sc6(SYS_pwrite64, (u64)fd, (u64)b, (u64)n, (u64)off, 0, 0); }

static void sleep_ms(u32 ms)
{
    struct timespec ts;
    ts.tv_sec  = (s64)(ms / 1000u);
    ts.tv_nsec = (s64)((ms % 1000u) * 1000000u);
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

static u64 now_us(void)
{
    struct timespec ts = {0, 0};
    sc6(SYS_clock_gettime, CLOCK_MONOTONIC, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL;
}

/* ---- Minimal freestanding string/format helpers ---- */
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == 0 && *b == 0; }
static int starts_with(const char *s, const char *p) { while (*p) { if (*s++ != *p++) return 0; } return 1; }
static int has_char(const char *s, char c) { while (*s) { if (*s++ == c) return 1; } return 0; }
static void scpy(char *d, const char *s) { while ((*d++ = *s++) != 0); }
static void scat(char *d, const char *s) { while (*d) d++; scpy(d, s); }
static void mset(void *d, u8 v, size_t n) { u8 *p = (u8 *)d; while (n--) *p++ = v; }

static void out_str(const char *s) { sys_write(1, s, slen(s)); }
static void err_str(const char *s) { sys_write(2, s, slen(s)); }

static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }

/* Configure the runtime IPC directory after validating against traversal/overflow. */
static int set_odji_dir(const char *dir)
{
    if (!dir || dir[0] != '/') return -1;
    size_t len = slen(dir);
    while (len > 1u && dir[len - 1u] == '/') len--;
    if (len == 0u || len >= ODJI_DIR_MAX - 32u) return -1;
    for (size_t i = 0u; i < len; ) {
        while (i < len && dir[i] == '/') i++;
        size_t seg = i;
        while (i < len && dir[i] != '/') i++;
        if (i - seg == 2u && dir[seg] == '.' && dir[seg + 1u] == '.') return -1;
    }
    for (size_t i = 0u; i < len; i++) g_odji_dir[i] = dir[i];
    g_odji_dir[len] = 0;
    return 0;
}

/* Format <g_odji_dir>/<leaf> safely within out[0..cap-1]. */
static void odji_path(char *out, size_t cap, const char *leaf)
{
    if (!cap) return;
    size_t n = 0u;
    for (const char *s = g_odji_dir; *s && n + 1u < cap; s++) out[n++] = *s;
    if (n > 0u && out[n - 1u] != '/' && n + 1u < cap) out[n++] = '/';
    for (const char *s = leaf; *s && n + 1u < cap; s++) out[n++] = *s;
    out[n] = 0;
}
static char *buf_u64(char *p, u64 v)
{
    char t[24]; int i = 0;
    if (v == 0) { *p++ = '0'; *p = 0; return p; }
    while (v) { t[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i--) *p++ = t[i];
    *p = 0;
    return p;
}
static char *buf_s64(char *p, s64 v) { if (v < 0) { *p++ = '-'; v = -v; } return buf_u64(p, (u64)v); }
static char *buf_hex16(char *p, u32 v)
{
    static const char H[] = "0123456789abcdef";
    for (int i = 3; i >= 0; i--) *p++ = H[(v >> (i * 4)) & 0xf];
    *p = 0;
    return p;
}

static u32 parse_hex(const char *s)
{
    u32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        char c = *s++; u32 d;
        if (c >= '0' && c <= '9') d = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
    }
    return v;
}

static s32 parse_dec(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (s32)parse_hex(s);
    s32 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* RMS x10 for full-scale signed I/Q needs up to 38 bits before sqrt. */
static u32 isqrt64(u64 x)
{
    u64 r = 0, bit = x >> 32 ? 1ULL << 62 : 1ULL << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Approximate 20*log10(x) in dB for x >= 1 using 6.02 dB/bit + linear mantissa interpolation */
static s32 approx_20log10(u32 x)
{
    if (x <= 1u) return 0;
    u32 bit = 0;
    u32 t = x;
    while (t > 1u) { t >>= 1; bit++; }
    /* frac in [0, 1024): (x - (1<<bit)) / (1<<bit) */
    u32 base = 1u << bit;
    u32 frac = (bit >= 10u) ? ((x - base) >> (bit - 10u)) : ((x - base) << (10u - bit));
    /* 20*log10(2) = 6.0206 dB; scaled x10 -> 60.2 */
    u32 db_x10 = bit * 60u + (frac * 60u) / 1024u;
    return (s32)(db_x10 / 10u);
}

/* ---- Standard 11x8 FPV Band Table (exact match with mods/mods/analog-menu/analog_menu.c) ---- */
static const char *const BAND_NAMES[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

static const u16 BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725}, /* 0: A (Boscam A) */
    {5733,5752,5771,5790,5809,5828,5847,5866}, /* 1: B (Boscam B) */
    {5705,5685,5665,5645,5885,5905,5925,5945}, /* 2: E (Boscam E) */
    {5740,5760,5780,5800,5820,5840,5860,5880}, /* 3: F (Fatshark) */
    {5658,5695,5732,5769,5806,5843,5880,5917}, /* 4: R (Raceband) */
    {5333,5373,5413,5453,5493,5533,5573,5613}, /* 5: L (Lowband)  */
    {5362,5399,5436,5473,5510,5547,5584,5621}, /* 6: D */
    {5325,5348,5371,5394,5417,5440,5463,5486}, /* 7: U */
    {5474,5492,5510,5528,5546,5564,5582,5600}, /* 8: O */
    {5653,5703,5753,5803,5853,5903,5953,6003}, /* 9: H */
    {4990,5020,5050,5080,5110,5140,5170,5200}  /* 10: X */
};

/* Map frequency MHz -> Sparrow2 NF channel (returns 0 if outside calibrated N3 5 GHz ranges) */
static u32 mhz_to_nf(u32 mhz)
{
    if (mhz >= 5130u && mhz <= 5249u) return 2064u + (mhz - 5130u); /* Band 1: 0x0810..0x0887 */
    if (mhz >= 5470u && mhz <= 5969u) return 2284u + (mhz - 5470u); /* Expanded Band 4: 0x08ec..0x0adf */
    return 0u;
}

/* ---- USB 3.0 usbfs transport to 2ca3:1020 iface 10 ---- */
static int read_sys_str(const char *path, char *buf, size_t max)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    s64 n = sys_read((int)fd, buf, max - 1);
    sys_close((int)fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return 0;
}

static void fmt_3dec(char *dst, u32 v)
{
    dst[0] = (char)('0' + (v / 100u) % 10u);
    dst[1] = (char)('0' + (v / 10u) % 10u);
    dst[2] = (char)('0' + v % 10u);
    dst[3] = 0;
}

static int open_sparrow2_bulk10(void)
{
    s64 dfd = sys_open("/sys/bus/usb/devices", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) return -1;
    static u8 dbuf[8192];
    char devpath[64]; devpath[0] = 0;
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *name = de->d_name;
            if (name[0] == '.' || has_char(name, ':')) continue;
            char p[160], tmp[32];
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idVendor");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != VID_DJI) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idProduct");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != PID_SPARROW2) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/busnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 bus = (u32)parse_dec(tmp);
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/devnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 dev = (u32)parse_dec(tmp);
            char b3[4], d3[4]; fmt_3dec(b3, bus); fmt_3dec(d3, dev);
            scpy(devpath, "/dev/bus/usb/"); scat(devpath, b3); scat(devpath, "/"); scat(devpath, d3);
            break;
        }
        if (devpath[0]) break;
    }
    sys_close((int)dfd);
    if (!devpath[0]) return -1;
    s64 fd = sys_open(devpath, O_RDWR, 0);
    if (fd < 0) return -1;
    u32 iface = IFACE_BULK10;
    if (sys_ioctl((int)fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        sys_close((int)fd);
        return -1;
    }
    return (int)fd;
}

static void close_sparrow2_bulk10(int fd)
{
    if (fd < 0) return;
    u32 iface = IFACE_BULK10;
    sys_ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    sys_close(fd);
}

static s64 bulk_xfer(int fd, u32 ep, void *buf, u32 len, u32 timeout_ms)
{
    struct usbdevfs_bulktransfer bt = { ep, len, timeout_ms, 0, buf };
    return sys_ioctl(fd, USBDEVFS_BULK, &bt);
}

static int bulk_read_exact(int fd, u8 *dst, u32 total, u32 timeout_ms)
{
    u32 got = 0, empty_reads = 0;
    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > 65536u ? 65536u : rem;
        s64 n = bulk_xfer(fd, EP_IN, dst + got, chunk, timeout_ms);
        if (n < 0) return -1;
        if (n == 0) {
            if (++empty_reads > 3) return -1;
            continue;
        }
        empty_reads = 0;
        got += (u32)n;
    }
    return 0;
}

#ifdef ODJI_PROFILE
static u64 g_prof_usb_us;   /* defined early: s2_cmd() accumulates into it */
#endif

static int s2_begin_reply(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                          struct odji_rsp *rsp, u32 tmo)
{
    /* Both protocol generations support 4/5. Only 3 needs the extension. */
    if (cmd == CMD_SET_BW_EX && (a0 == 4u || a0 == 5u)) {
        cmd = CMD_SET_BW;
        a1 = 0;
    }
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) return -1;
    *rsp = (struct odji_rsp){0};
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) return -1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd) return -1;
    return 0;
}

static int s2_cmd_impl(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                       struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    if (s2_begin_reply(fd, cmd, a0, a1, a2, a3, rsp, tmo) != 0) return -1;
    if (rsp->len > 0) {
        if (!payload || rsp->len > max_len) return -1;
        if (bulk_read_exact(fd, (u8 *)payload, rsp->len, tmo) != 0) return -1;
    }
    return 0;
}

#ifdef ODJI_PROFILE
/* Attribute USB round-trip + bulk transfer time separately from the demod, so
 * analog.status can say whether a slow loop is the link or the CPU. */
static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    u64 t0 = now_us();
    int rc = s2_cmd_impl(fd, cmd, a0, a1, a2, a3, rsp, payload, max_len, tmo);
    g_prof_usb_us += now_us() - t0;
    return rc;
}
#else
#define s2_cmd s2_cmd_impl
#endif

/* ---- Read E3T CPU/SoC temperature in Celsius ---- */
static s32 read_soc_temp_c(void)
{
    char tmp[32];
    if (read_sys_str("/sys/class/thermal/thermal_zone0/temp", tmp, sizeof(tmp)) != 0)
        return -1;
    const char *p = tmp;
    if (*p < '0' || *p > '9') return -1;
    s32 value = 0;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p++ - '0');
        if (value > 125999) return -1;
    }
    while (*p == '\n' || *p == '\r') ++p;
    if (*p) return -1;
    if (value >= 1000) value /= 1000;
    return value <= 125 ? value : -1;
}

/* ---- Atomic file writer ---- */
static int write_file_atomic(const char *tmp_path, const char *final_path, const void *buf, size_t len)
{
    s64 fd = sys_open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    const u8 *p = (const u8 *)buf;
    while (off < len) {
        s64 n = sys_write((int)fd, p + off, len - off);
        if (n <= 0) { sys_close((int)fd); return -1; }
        off += (size_t)n;
    }
    /* Deferred file errors must not make a failed canvas appear current. */
    if (sys_close((int)fd) != 0) return -1;
    return sys_rename(tmp_path, final_path) == 0 ? 0 : -1;
}

/* Write atomically to <g_odji_dir>/<final_leaf> via <g_odji_dir>/<tmp_leaf>. */
static int odji_write_atomic(const char *tmp_leaf, const char *final_leaf, const void *buf, size_t len)
{
    char tpath[ODJI_DIR_MAX + 32u];
    char fpath[ODJI_DIR_MAX + 32u];
    odji_path(tpath, sizeof(tpath), tmp_leaf);
    odji_path(fpath, sizeof(fpath), final_leaf);
    return write_file_atomic(tpath, fpath, buf, len);
}

/* Save an I/Q capture buffer under <g_odji_dir>/capture_<freq>MHz.iq. */
static void save_iq_capture(u32 freq, const void *buf, size_t len)
{
    char leaf[48], *lp = leaf;
    lp = buf_str(lp, "capture_");
    lp = buf_u64(lp, freq);
    buf_str(lp, "MHz.iq");
    odji_write_atomic("capture.tmp", leaf, buf, len);
}

/* ---- Fixed-point 256-point Radix-2 FFT + FM Discriminator ---- */
/* Q15 sin table for angles 0..64 (0..pi/2), generated with round(32767*sin(k*pi/128)) */
static const s16 SIN_Q15[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static s16 lut_sin(u32 idx256)
{
    idx256 &= 255u;
    if (idx256 <= 64u)  return SIN_Q15[idx256];
    if (idx256 <= 128u) return SIN_Q15[128u - idx256];
    if (idx256 <= 192u) return (s16)(-SIN_Q15[idx256 - 128u]);
    return (s16)(-SIN_Q15[256u - idx256]);
}
static s16 lut_cos(u32 idx256) { return lut_sin(idx256 + 64u); }

static void fft256(s32 *re, s32 *im)
{
    /* Bit-reversal permutation */
    for (u32 i = 1u, j = 0u; i < 256u; i++) {
        u32 bit = 128u;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            s32 tr = re[i]; re[i] = re[j]; re[j] = tr;
            s32 ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* Radix-2 DIT stages */
    for (u32 len = 2u; len <= 256u; len <<= 1) {
        u32 half = len >> 1;
        u32 step = 256u / len;
        for (u32 i = 0u; i < 256u; i += len) {
            u32 ang = 0u;
            for (u32 j = 0u; j < half; j++) {
                s32 wr = lut_cos(ang);
                s32 wi = -lut_sin(ang);
                u32 u = i + j, v = u + half;
                s32 tr = (s32)(((s64)re[v] * wr - (s64)im[v] * wi) >> 15);
                s32 ti = (s32)(((s64)re[v] * wi + (s64)im[v] * wr) >> 15);
                re[v] = (re[u] - tr) >> 1;
                im[v] = (im[u] - ti) >> 1;
                re[u] = (re[u] + tr) >> 1;
                im[u] = (im[u] + ti) >> 1;
                ang += step;
            }
        }
    }
}

/* Fast integer FM phase discriminator: returns instantaneous freq in [-127, +127] */
static inline s32 fast_fm_discrim(s32 i0, s32 q0, s32 i1, s32 q1)
{
    /* z1 * conj(z0) = (i1*i0 + q1*q0) + j*(q1*i0 - i1*q0) */
    s64 dot   = (s64)i1 * i0 + (s64)q1 * q0;
    s64 cross = (s64)q1 * i0 - (s64)i1 * q0;
    s64 ad = dot < 0 ? -dot : dot;
    s64 ac = cross < 0 ? -cross : cross;
    s64 denom = ad + ac + 1;
    /* Octant-approximate atan2 scaled to [-127, +127] */
    s32 r;
    if (dot >= 0) {
        r = (cross * 64) / denom;
    } else {
        s32 sgn = (cross >= 0) ? 1 : -1;
        r = sgn * (127 - (ad * 64) / denom);
    }
    return r;
}

/* ---- Global daemon & DSP state (static BSS) ---- */
#define ANALOG_IQ_BYTES  0x001e0000u  /* 1,966,080 B = 16.00 ms @ 15.36 MSPS (1-ant un-duplicated) */
static u8  g_iq_buf[ANALOG_IQ_BYTES]; /* ~1.9 MiB I/Q capture buffer */
static s16 g_demod_iq[245760 * 2];    /* DC-centered de-interleaved I/Q for FM-CVBS demod */
static fm_cvbs_demod_t g_demod;
static int g_demod_inited;
static u32 g_psd_db[256];             /* latest 256-bin FFT PSD (0..100 dB) */
static u32 g_psd_peak[256];       /* peak-hold PSD */
static u8  g_waterfall[120][256]; /* 120-row scrolling waterfall */
static u32 g_wf_row;
static s8  g_fm_scope[512];       /* demodulated FM baseband waveform preview */
static u32 g_scan_rms[11][8];     /* x100 RMS from last channel scan */
static s32 g_scan_db[11][8];      /* estimated dBm from last channel scan */
static u8  g_scan_hit[11][8];     /* 1 = active carrier above noise floor */
static char g_scan_mask_hex[24] = "0000000000000000000000";

static struct {
    struct sdr_canvas_hdr hdr;
    u32 pixels[CANVAS_W * CANVAS_H];
} g_canvas;

#include "canvas_shm.h"

/* Shared-memory canvas (POC 1.6): with --canvas-shm the daemon renders into
 * g_canvas as before and publishes with plain memory stores into one mmap'd
 * region — no per-field write() of 921 KB.  The mod maps the same file and
 * snaps complete frames through the same seqlock.  Any setup failure falls
 * back to the persistent-fd/.bin path below. */
static volatile odji_canvas_shm_t *g_canvas_shm = 0;
static int             g_canvas_shm_mode = 0;
static int canvas_shm_init(void)
{
    char shm_path[ODJI_DIR_MAX];
    odji_path(shm_path, sizeof(shm_path), "sdr-canvas.shm");
    s64 fd = sys_open(shm_path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;
    if (sys_ftruncate((int)fd, (s64)sizeof(odji_canvas_shm_t)) != 0) {
        sys_close((int)fd);
        return -1;
    }
    s64 m = sc6(SYS_mmap, 0, (u64)sizeof(odji_canvas_shm_t),
                (u64)(PROT_READ | PROT_WRITE), (u64)MAP_SHARED, (u64)fd, 0);
    sys_close((int)fd);
    if (m < 0) return -1;
    g_canvas_shm = (volatile odji_canvas_shm_t *)(uintptr_t)m;
    if (g_canvas_shm->hdr.magic != ODJI_CANVAS_MAGIC) {
        g_canvas_shm->hdr.magic = ODJI_CANVAS_MAGIC;
        g_canvas_shm->hdr.w = CANVAS_W;
        g_canvas_shm->hdr.h = CANVAS_H;
        g_canvas_shm->hdr.seq = 2u; /* even: idle, no frame yet */
    }
    return 0;
}

/* Publish the canvas through one persistent fd instead of
 * open/write/close/rename every frame.  The rename path created a new inode
 * per frame (f2fs metadata churn + write amplification); the fd path overwrites
 * the same inode.  A seqlock in the header lets the reader detect a torn frame.
 * On any short write we close the fd and let the caller fall back to the atomic
 * path, so a broken persistent fd can never leave a stale canvas behind. */
static s64 g_canvas_fd  = -1;
static u32 g_canvas_seq = 0u;

static int canvas_publish(void)
{
    if (g_canvas_shm_mode) {
        if (!g_canvas_shm && canvas_shm_init() != 0) g_canvas_shm_mode = 0;
        else {
            odji_canvas_shm_publish(g_canvas_shm, g_canvas.hdr.mode,
                                    g_canvas.hdr.freq_mhz, g_canvas.hdr.signal_db,
                                    g_canvas.hdr.ant_sel, g_canvas.hdr.hsync_score,
                                    g_canvas.pixels);
            g_canvas_seq += 2u;
            return 0;
        }
    }
    const u32 seq = g_canvas_seq + 2u;
    g_canvas_seq = seq;                 /* advance even if we fall back below */
    g_canvas.hdr.reserved[0] = 1u;      /* protocol: seqlock in seq */
    g_canvas.hdr.seq = seq;             /* even: a complete frame */
    if (g_canvas_fd < 0) {
        char cpath[ODJI_DIR_MAX + 32u];
        odji_path(cpath, sizeof(cpath), "sdr-canvas.bin");
        g_canvas_fd = sys_open(cpath, O_RDWR | O_CREAT, 0644);
        if (g_canvas_fd < 0) return -1;
        if (sys_ftruncate((int)g_canvas_fd, (s64)sizeof(g_canvas)) != 0) {
            sys_close((int)g_canvas_fd);
            g_canvas_fd = -1;
            return -1;
        }
    }
    g_canvas.hdr.seq = seq | 1u;        /* odd: writer active */
    if (sys_pwrite((int)g_canvas_fd, &g_canvas.hdr, sizeof(g_canvas.hdr), 0)
            != (s64)sizeof(g_canvas.hdr)) goto fail;
    if (sys_pwrite((int)g_canvas_fd, g_canvas.pixels, sizeof(g_canvas.pixels),
                   (s64)sizeof(g_canvas.hdr)) != (s64)sizeof(g_canvas.pixels)) goto fail;
    g_canvas.hdr.seq = seq;             /* even: frame complete */
    if (sys_pwrite((int)g_canvas_fd, &g_canvas.hdr, sizeof(g_canvas.hdr), 0)
            != (s64)sizeof(g_canvas.hdr)) goto fail;
    return 0;
fail:
    g_canvas.hdr.seq = seq;             /* leave a valid even header for the fallback */
    sys_close((int)g_canvas_fd);
    g_canvas_fd = -1;
    return -1;
}

/* Analog route / antenna selection (toggles exposed via analog.cmd, CLI and menu). */
static int             g_target_g3 = 0;
static odji_route_t    g_route = ODJI_ROUTE_HOST_I16;
/* G3's pair captures default to half the N3 snapshot size: the 1.9 MiB
 * 2-lane frame is ~12.5 ms and can lap the DMA ring before USB drains it.
 * `set-window` overrides this at runtime for measurement. */
static u32             g_iq_window = 0u;   /* capture window override in bytes (0 = per-target default) */
static u32 analog_iq_bytes(void)
{
    u32 want = g_iq_window ? g_iq_window
                           : (g_target_g3 ? 0x000f0000u : ANALOG_IQ_BYTES);
    if (want > sizeof(g_iq_buf)) want = sizeof(g_iq_buf);
    if (want < 0x4000u)          want = 0x4000u;
    return want & ~0xffu;   /* whole 8-byte I/Q pairs, 256-byte aligned */
}
static odji_ant_mode_t g_ant_mode = ODJI_ANT_AUTO;
static u32             g_ant_mask = 0x0cu;   /* effective hardware mask */
static u32             g_ant_word = 0u;      /* effective lane for single-chain routes */
static u32             g_ant_auto_mask = 0x04u;
static u32             g_ant_auto_word = 0u;
static u32             g_ant_scan_rms[8];    /* last AUTO scan, per probed mask */
static u32             g_ant_scan_mask[8];   /* mask for each g_ant_scan_rms entry */
static u32             g_ant_scan_n = 0u;
/* Full antenna survey: every single chain + every 2-chain pair. */
#define ANT_SURVEY_MAX 16u
static u32             g_survey_mask[ANT_SURVEY_MAX];
static u32             g_survey_kind[ANT_SURVEY_MAX]; /* 0 = single, 1 = pair */
static u32             g_survey_rms0[ANT_SURVEY_MAX];
static u32             g_survey_rms1[ANT_SURVEY_MAX];
static s32             g_survey_corr[ANT_SURVEY_MAX]; /* permille, -1000..1000 */
static s32             g_survey_sign[ANT_SURVEY_MAX];
static u32             g_survey_n = 0u;
static u32             g_survey_best_mask = 0u;
static u32             g_survey_best_rms = 0u;
static u32             g_demod_rate = 15360000u;
static u32             g_demod_seq = 0u;   /* continuous-intake sequence */
static u32             g_phase_decim = 0u; /* AP8: keep every 2nd phase byte */
static u32             g_bw_code = 4u;     /* analog DFE bandwidth: 3=7.68, 4=15.36, 5=30.72 MSPS */
/* User-selected standard: 0 = AUTO, 1 = NTSC, 2 = PAL (analog.cmd set-standard). */
static u32             g_std_sel = 0u;
static u32             g_last_hsync = 0u;

/* (Re)initialise the demod at a route's sample rate while preserving the
 * user's standard choice: fm_cvbs_init() resets force_std to AUTO. */
static void demod_init(u32 rate)
{
    fm_cvbs_init(&g_demod, rate, 1);
    g_demod_inited = 1;
    g_demod_rate = rate;
    if (g_std_sel != 0u)
        fm_cvbs_set_std(&g_demod, (g_std_sel == 2u) ? CVBS_STD_PAL : CVBS_STD_NTSC);
}

static u32             g_last_cvbs = 0u;
static odji_rx_state g_rx;
static int g_low_latency;

/* Read only the saved AP8 option, after --dir has been processed. Explicit
 * CLI settings take precedence. Missing/old configurations stay NORMAL. */
static int startup_latency(int override)
{
    if (override >= 0) return override;
    char path[ODJI_DIR_MAX], conf[2048];
    odji_path(path, sizeof path, "analog.conf");
    if (read_sys_str(path, conf, sizeof conf) < 0) return 0;
    for (char *p = conf; *p; ) {
        char *line = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        if (*p) *p++ = 0;
        if (starts_with(line, "low_latency=")) return streq(line, "low_latency=1");
    }
    return 0;
}

static int g_rx_lane = -1, g_quality0 = -1, g_quality1 = -1;
static u64 g_canvas_last_us;
static void reset_video(void)
{
    mset(&g_rx, 0, sizeof g_rx);
    g_demod_inited = 0;
    g_last_hsync = g_last_cvbs = 0;
    g_rx_lane = g_quality0 = g_quality1 = -1;
    g_canvas_last_us = 0;
}

/* Meter refresh only. New synchronized fields have their own cadence. */
#define CANVAS_MIN_INTERVAL_US 16000u

#ifdef ODJI_PROFILE
/* On-device stage timing.  Build with -DODJI_PROFILE and the analog loop
 * reports where the wall time goes in analog.status (cpu_busy / cpu_canvas /
 * loop_ms / in_mbps).  This is the measurement the FINDINGS_LOG has been
 * missing: it separates USB+capture from demod from canvas I/O. */
static u64 g_prof_stream_canvas_us;
static u64 g_prof_busy_us, g_prof_canvas_us, g_prof_loop_us, g_prof_last_us;
static u32 g_prof_busy_pct, g_prof_canvas_pct, g_prof_usb_pct, g_prof_demod_pct;
static u32 g_prof_loop_ms, g_prof_mbps_x10;
static u32 g_prof_n;
static u64 g_prof_bytes;

static void prof_tick(u64 busy_us, u64 canvas_us, u64 bytes)
{
    u64 t = now_us();
    u64 period = g_prof_last_us ? (t - g_prof_last_us) : 0u;
    g_prof_last_us = t;
    g_prof_busy_us   += busy_us;
    g_prof_canvas_us += canvas_us;
    g_prof_loop_us   += period;
    g_prof_bytes     += bytes;
    if (++g_prof_n >= 16u) {
        u64 lp = g_prof_loop_us ? g_prof_loop_us : 1u;
        g_prof_busy_pct   = (u32)((g_prof_busy_us * 100u) / lp);
        g_prof_canvas_pct = (u32)((g_prof_canvas_us * 100u) / lp);
        g_prof_usb_pct    = (u32)((g_prof_usb_us * 100u) / lp);
        /* Everything in the route that is not USB command time: unroll, DC,
         * demod, FFT.  Split it further by comparing ap8 vs host16. */
        g_prof_demod_pct  = (g_prof_busy_pct > g_prof_usb_pct)
                                ? (g_prof_busy_pct - g_prof_usb_pct) : 0u;
        g_prof_loop_ms    = (u32)(g_prof_loop_us / g_prof_n / 1000u);
        g_prof_mbps_x10   = (u32)((g_prof_bytes * 10u) / lp);
        g_prof_busy_us = g_prof_canvas_us = g_prof_loop_us = g_prof_usb_us = g_prof_bytes = 0;
        g_prof_n = 0;
    }
}
#endif
/* Capture-stall watchdog.  The RX-dump DMA write pointer at 0x5002005c drops to 0 and
 * stays there when the capture path wedges; only a full bring-up clears it. */
static u32             g_dma_ptr = 1u;
static u32             g_stall = 0u;
static u32             g_stall_hits = 0u;
static u32             g_stall_checks = 0u;

/* Tiny 5x7 ASCII bitmap font (uppercase + digits + symbols) for canvas HUD */
static u8 font5x7_row(char c, int r)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    static const u8 DIG[10][7] = {
        {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
        {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e},
        {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
        {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}
    };
    static const u8 LET[26][7] = {
        {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
        {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
        {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
        {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
        {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
        {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
        {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}
    };
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c == '-') return (r == 3) ? 0x1f : 0;
    if (c == '+') return (r == 3) ? 0x1f : (r >= 1 && r <= 5) ? 0x04 : 0;
    if (c == '.') return (r == 6) ? 0x04 : 0;
    if (c == ':') return (r == 2 || r == 5) ? 0x04 : 0;
    if (c == '|') return 0x04;
    if (c == '/') return (r >= 1 && r <= 5) ? (u8)(1u << (r - 1)) : 0;
    return 0;
}

static void px_fill(u32 x, u32 y, u32 w, u32 h, u32 col)
{
    for (u32 j = 0; j < h && (y + j) < CANVAS_H; j++) {
        u32 *row = &g_canvas.pixels[(y + j) * CANVAS_W];
        for (u32 i = 0; i < w && (x + i) < CANVAS_W; i++) row[x + i] = col;
    }
}

static void px_text(u32 x, u32 y, const char *s, u32 col)
{
    while (*s && x + 6 < CANVAS_W) {
        for (int r = 0; r < 7; r++) {
            u8 bits = font5x7_row(*s, r);
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    if (y + (u32)r < CANVAS_H && x + (u32)c < CANVAS_W)
                        g_canvas.pixels[(y + (u32)r) * CANVAS_W + (x + (u32)c)] = col;
                }
            }
        }
        x += 6;
        s++;
    }
}

static u32 thermal_color(u8 v)
{
    /* Dark blue -> cyan -> green -> yellow -> bright red */
    u32 r, g, b;
    if (v < 64u)       { r = 4; g = v * 2u; b = 32u + v * 3u; }
    else if (v < 128u) { u32 t = v - 64u; r = 4; g = 128u + t * 2u; b = 224u - t * 3u; }
    else if (v < 192u) { u32 t = v - 128u; r = t * 4u; g = 255u; b = 32u - (t >> 1); }
    else               { u32 t = v - 192u; r = 255u; g = 255u - t * 4u; b = t * 2u; }
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static int render_canvas(u32 mode, u32 freq_mhz, const char *band_lbl, u32 ch_num,
                          s32 sig_db, u32 ant_sel, u32 hsync_score, u32 seq, int use_cvbs)
{
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;

    if (use_cvbs) {
        fm_cvbs_blit_640x360(&g_demod, g_canvas.pixels, (int)CANVAS_W);
        px_fill(0, 0, CANVAS_W, 24, 0xd0102434);
        px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
        char hud[128], *p = hud;
        p = buf_str(p, "ODJI SDR ");
        p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
        p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, "M | ");
        p = buf_s64(p, sig_db); p = buf_str(p, "dBm | ");
        p = buf_str(p, g_demod.detected_std == CVBS_STD_PAL ? "PAL " : "NTSC ");
        p = buf_str(p, g_demod.color_locked ? "CLR | H" : "BW | H");
        p = buf_u64(p, g_demod.hsync_count);
        p = buf_str(p, " V"); buf_u64(p, g_demod.vsync_count);
        px_text(8, 8, hud, 0xffe8f7ff);
        if (canvas_publish() == 0) return 0;
        return odji_write_atomic("sdr-canvas.bin.tmp", "sdr-canvas.bin", &g_canvas, sizeof(g_canvas));
    }

    /* Background */
    px_fill(0, 0, CANVAS_W, CANVAS_H, 0xff08121a);

    /* Top HUD bar (24 px) */
    px_fill(0, 0, CANVAS_W, 24, 0xff102434);
    px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
    char hud[128], *p = hud;
    p = buf_str(p, "ODJI SPARROW2 SDR | ");
    p = buf_str(p, mode == 2 ? "SCANNING " : (mode == 1 ? "ANALOG " : "DIGITAL "));
    p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
    p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, " MHZ | ");
    p = buf_s64(p, sig_db); p = buf_str(p, " DBM | ");
    p = buf_str(p, odji_ant_label(g_ant_mode));
    p = buf_str(p, " "); p = buf_str(p, odji_route_label(g_route));
    p = buf_str(p, " | SYNC "); buf_u64(p, hsync_score);
    px_text(8, 8, hud, 0xffe8f7ff);

    /* Left top: 256-bin live RF Spectrum (x=12..524, y=32..148 -> 512x116) */
    px_fill(12, 32, 512, 116, 0xff050c12);
    for (u32 gy = 48; gy < 148; gy += 24) px_fill(12, gy, 512, 1, 0xff142636);
    px_fill(12 + 256, 32, 1, 116, 0xff244056); /* center freq marker */
    for (u32 i = 0; i < 256; i++) {
        u32 v = g_psd_db[i]; if (v > 100u) v = 100u;
        u32 pk = g_psd_peak[i]; if (pk > 100u) pk = 100u;
        u32 h  = (v * 110u) / 100u;
        u32 hp = (pk * 110u) / 100u;
        u32 x  = 12u + i * 2u;
        if (h > 0) px_fill(x, 146u - h, 2, h, 0xff2fd3c8);
        px_fill(x, 146u - hp, 2, 2, 0xffb6ff3b);
    }
    px_text(16, 35, "LIVE 15.36 MSPS RF SPECTRUM (ANT2/3)", 0xff7de3ff);

    /* Left bottom: 120-row scrolling RF Waterfall (x=12..524, y=156..276) */
    for (u32 r = 0; r < 120u; r++) {
        u32 src_r = (g_wf_row + 120u - 1u - r) % 120u;
        u32 *dst = &g_canvas.pixels[(156u + r) * CANVAS_W + 12u];
        for (u32 i = 0; i < 256u; i++) {
            u32 col = thermal_color(g_waterfall[src_r][i]);
            dst[i * 2u] = col;
            dst[i * 2u + 1u] = col;
        }
    }
    px_text(16, 159, "WATERFALL", 0xffe8f7ff);

    /* Bottom strip: Demodulated FM Baseband Scope (x=12..524, y=284..352) */
    px_fill(12, 284, 512, 68, 0xff050c12);
    px_fill(12, 318, 512, 1, 0xff142636);
    for (u32 i = 0; i < 512u; i++) {
        s32 y = 318 - ((s32)g_fm_scope[i] * 28) / 128;
        if (y < 286) y = 286;
        if (y > 350) y = 350;
        g_canvas.pixels[(u32)y * CANVAS_W + 12u + i] = 0xffb6ff3b;
    }
    px_text(16, 287, "FM VIDEO DISCRIMINATOR BASEBAND", 0xff7c93a3);

    /* Right column: 5.8 GHz Raceband R1-R8 Live Channel Scanner Bars (x=532..632, y=32..352) */
    px_fill(532, 32, 100, 320, 0xff0c1a26);
    px_text(538, 38, "RACEBAND R1-R8", 0xffb6ff3b);
    for (u32 c = 0; c < 8u; c++) {
        u32 y = 56u + c * 36u;
        char lbl[16], *lp = lbl;
        lp = buf_str(lp, "R"); lp = buf_u64(lp, c + 1u);
        lp = buf_str(lp, " "); buf_u64(lp, BAND_FREQ[4][c]);
        u32 col_txt = (BAND_FREQ[4][c] == freq_mhz) ? 0xffb6ff3b : 0xffe8f7ff;
        px_text(538, y, lbl, col_txt);
        /* Signal bar */
        s32 db = g_scan_db[4][c];
        if (db == 0) db = -105;
        s32 norm = db + 110;
        if (norm < 2) norm = 2;
        if (norm > 80) norm = 80;
        u32 bw = (u32)((norm * 86) / 80);
        u32 bcol = g_scan_hit[4][c] ? 0xffb6ff3b : 0xff2fd3c8;
        px_fill(538, y + 12u, 86, 10, 0xff142838);
        px_fill(538, y + 12u, bw, 10, bcol);
    }

    if (canvas_publish() == 0) return 0;
    return odji_write_atomic("sdr-canvas.bin.tmp", "sdr-canvas.bin", &g_canvas, sizeof(g_canvas));
}

static void save_canvas_ppm(const char *path)
{
    s64 fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const char *hdr = "P6\n640 360\n255\n";
    sys_write((int)fd, hdr, slen(hdr));
    static u8 row_rgb[CANVAS_W * 3u];
    for (u32 y = 0; y < CANVAS_H; y++) {
        for (u32 x = 0; x < CANVAS_W; x++) {
            u32 p = g_canvas.pixels[y * CANVAS_W + x];
            row_rgb[x * 3u + 0u] = (u8)((p >> 16) & 0xffu);
            row_rgb[x * 3u + 1u] = (u8)((p >> 8)  & 0xffu);
            row_rgb[x * 3u + 2u] = (u8)(p & 0xffu);
        }
        sys_write((int)fd, row_rgb, sizeof(row_rgb));
    }
    sys_close((int)fd);
}

/* ---- Build 88-bit hex scan_mask matching analog_menu.c (11 bands x 8 channels) ---- */
static void update_scan_mask_hex(void)
{
    static const char H[] = "0123456789abcdef";
    /* analog_menu.c checks bit (b*8 + c) from LSB of the hex string (22 hex digits = 88 bits) */
    for (int nib = 21; nib >= 0; nib--) {
        u32 v = 0;
        for (int k = 0; k < 4; k++) {
            int bit = nib * 4 + k;
            int b = bit / 8;
            int c = bit % 8;
            if (b < 11 && c < 8 && g_scan_hit[b][c]) v |= (1u << k);
        }
        g_scan_mask_hex[21 - nib] = H[v & 0xfu];
    }
    g_scan_mask_hex[22] = 0;
}

static u32 g_search_hold = 0u, g_gain_db = 0u, g_slow_dc = 0u;

/* ---- Write atomic /data/local/tmp/odji/analog.status ---- */
static void write_analog_status(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    char buf[2048], *p = buf;
    const u64 now = now_us();
    odji_rx_tick(&g_rx, now);
    s32 tc = read_soc_temp_c();
    p = buf_str(p, "link=");      p = buf_u64(p, (u64)(link ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "armed=0\n");
    p = buf_str(p, "signal_db="); p = buf_s64(p, signal_db);           p = buf_str(p, "\n");
    if (tc >= 0) { p = buf_str(p, "temp_c="); p = buf_s64(p, tc); p = buf_str(p, "\n"); }
    p = buf_str(p, "frames=");    p = buf_u64(p, frames);              p = buf_str(p, "\n");
    p = buf_str(p, "uptime_s=");  p = buf_u64(p, uptime_s);            p = buf_str(p, "\n");
    p = buf_str(p, "die=Sparrow2-USB3-5G\n");
#ifdef ODJI_PROFILE
    p = buf_str(p, "cpu_busy=");   p = buf_u64(p, g_prof_busy_pct);   p = buf_str(p, "\n");
    p = buf_str(p, "cpu_usb=");    p = buf_u64(p, g_prof_usb_pct);    p = buf_str(p, "\n");
    p = buf_str(p, "cpu_demod=");  p = buf_u64(p, g_prof_demod_pct);  p = buf_str(p, "\n");
    p = buf_str(p, "cpu_canvas="); p = buf_u64(p, g_prof_canvas_pct); p = buf_str(p, "\n");
    p = buf_str(p, "loop_ms=");    p = buf_u64(p, g_prof_loop_ms);    p = buf_str(p, "\n");
    p = buf_str(p, "in_mbps=");    p = buf_u64(p, g_prof_mbps_x10 / 10u);
    p = buf_str(p, ".");           p = buf_u64(p, g_prof_mbps_x10 % 10u); p = buf_str(p, "\n");
#endif
    p = buf_str(p, "route=");     p = buf_str(p, odji_route_name(g_route)); p = buf_str(p, "\n");
    p = buf_str(p, "ant_mode=");  p = buf_str(p, odji_ant_name(g_ant_mode)); p = buf_str(p, "\n");
    p = buf_str(p, "ant_mask=0x"); p = buf_hex16(p, g_ant_mask); p = buf_str(p, "\n");
    p = buf_str(p, "ant_word=");  p = buf_u64(p, g_ant_word); p = buf_str(p, "\n");
    p = buf_str(p, "ant_rms=");
    for (u32 i = 0; i < g_ant_scan_n; i++) {
        p = buf_u64(p, g_ant_scan_rms[i]);
        if (i + 1u < g_ant_scan_n) p = buf_str(p, ";");
    }
    p = buf_str(p, "\n");
    p = buf_str(p, "ant_scan=");
    for (u32 i = 0; i < g_ant_scan_n; i++) {
        p = buf_str(p, "0x"); p = buf_hex16(p, g_ant_scan_mask[i]);
        p = buf_str(p, ":"); p = buf_u64(p, g_ant_scan_rms[i]);
        if (i + 1u < g_ant_scan_n) p = buf_str(p, ";");
    }
    p = buf_str(p, "\n");
    p = buf_str(p, "ant_role=");
    p = buf_str(p, odji_ant_role_name(odji_ant_role_for(g_ant_mode)));
    p = buf_str(p, "\n");
    p = buf_str(p, "ant_survey_n="); p = buf_u64(p, g_survey_n); p = buf_str(p, "\n");
    p = buf_str(p, "ant_survey_best=0x"); p = buf_hex16(p, g_survey_best_mask);
    p = buf_str(p, ":"); p = buf_u64(p, g_survey_best_rms); p = buf_str(p, "\n");
    p = buf_str(p, "standard="); p = buf_str(p, g_std_sel == 2u ? "pal" : (g_std_sel == 1u ? "ntsc" : "auto")); p = buf_str(p, "\n");
    p = buf_str(p, "decim="); p = buf_u64(p, g_phase_decim); p = buf_str(p, "\n");
    p = buf_str(p, "bw="); p = buf_u64(p, g_bw_code); p = buf_str(p, "\n");
    p = buf_str(p, "window="); p = buf_u64(p, analog_iq_bytes()); p = buf_str(p, "\n");
    p = buf_str(p, "detected="); p = buf_str(p, g_demod.detected_std == CVBS_STD_PAL ? "pal" : "ntsc"); p = buf_str(p, "\n");
    /* Raw evidence behind `detected`: lines counted in the last complete field
     * (312 PAL / 262 NTSC) and the active height the decoder is rendering.
     * With a forced standard these only prove the geometry, not the source. */
    p = buf_str(p, "lines="); p = buf_u64(p, (u64)g_demod.field_len_hint); p = buf_str(p, "\n");
    p = buf_str(p, "out_h="); p = buf_u64(p, (u64)g_demod.out_h); p = buf_str(p, "\n");
    /* V-sync and completed-field counters.  Their rate is the only reliable
     * PAL/NTSC discriminator in this capture regime: a 4-8 ms one-shot window
     * never contains a whole field, but the streaming routes see contiguous
     * data, so 50/s = PAL and 59.94/s = NTSC. */
    p = buf_str(p, "vsync="); p = buf_u64(p, g_demod.vsync_count); p = buf_str(p, "\n");
    p = buf_str(p, "vsync_gap="); p = buf_u64(p, g_demod.vsync_gap_samples); p = buf_str(p, "\n");
    /* Long-run H-sync rate over every sample the demod has processed.  Both
     * counters advance only on processed samples, so capture gaps cancel out:
     * PAL = 15,625 Hz, NTSC = 15,734.27 Hz.  Needs ~1 s of captured samples to
     * resolve the 0.7 % difference. */
    {
        u64 hz = 0;
        if (g_demod.sample_pos != 0u) {
            hz = (u64)g_demod.hsync_count * (u64)g_demod.sample_rate_hz / g_demod.sample_pos;
        }
        p = buf_str(p, "hsync_hz="); p = buf_u64(p, hz); p = buf_str(p, "\n");
    }
    p = buf_str(p, "nom_line="); p = buf_u64(p, (u64)(g_demod.nom_line_samples + 0.5f)); p = buf_str(p, "\n");
    /* Measured mean line length * 100 (PAL 98304, NTSC 97621 @ 15.36 MSPS). */
    p = buf_str(p, "line_avg="); p = buf_u64(p, g_demod.line_avg_x100); p = buf_str(p, "\n");
    p = buf_str(p, "fields="); p = buf_u64(p, g_demod.frames_completed); p = buf_str(p, "\n");
    p = buf_str(p, "snr_db="); p = buf_s64(p, (s64)(g_demod.est_snr_db + 0.5f)); p = buf_str(p, "\n");
    p = buf_str(p, "hsync="); p = buf_u64(p, g_last_hsync); p = buf_str(p, "\n");
    p = buf_str(p, "cvbs="); p = buf_u64(p, g_last_cvbs); p = buf_str(p, "\n");
    p = buf_str(p, "video_sticky="); p = buf_u64(p, g_rx.last_canvas_us != 0); p = buf_str(p, "\n");
    p = buf_str(p, "video_live="); p = buf_u64(p, odji_rx_live(&g_rx, now)); p = buf_str(p, "\n");
    p = buf_str(p, "video_age_ms="); p = buf_s64(p, odji_rx_age_ms(&g_rx, now)); p = buf_str(p, "\n");
    p = buf_str(p, "canvas_age_ms="); p = buf_s64(p, odji_rx_canvas_age_ms(&g_rx, now)); p = buf_str(p, "\n");
    p = buf_str(p, "max_gap_ms="); p = buf_u64(p, odji_rx_max_gap_ms(&g_rx, now)); p = buf_str(p, "\n");
    p = buf_str(p, "synced_fields="); p = buf_u64(p, g_rx.fields); p = buf_str(p, "\n");
    p = buf_str(p, "video_published="); p = buf_u64(p, g_rx.published); p = buf_str(p, "\n");
    p = buf_str(p, "field_hz="); p = buf_u64(p, g_rx.field_hz); p = buf_str(p, "\n");
    p = buf_str(p, "canvas_hz="); p = buf_u64(p, g_rx.canvas_hz); p = buf_str(p, "\n");
    p = buf_str(p, "ant_switches="); p = buf_u64(p, g_rx.switches); p = buf_str(p, "\n");
    p = buf_str(p, "rx_lane="); p = buf_s64(p, g_rx_lane); p = buf_str(p, "\n");
    p = buf_str(p, "quality0="); p = buf_s64(p, g_quality0); p = buf_str(p, "\n");
    p = buf_str(p, "quality1="); p = buf_s64(p, g_quality1); p = buf_str(p, "\n");
    p = buf_str(p, g_low_latency ? "latency=low\n" : "latency=normal\n");
    p = buf_str(p, "stall="); p = buf_u64(p, g_stall); p = buf_str(p, "\n");
    p = buf_str(p, "stall_checks="); p = buf_u64(p, g_stall_checks); p = buf_str(p, "\n");
    p = buf_str(p, "dma_ptr="); p = buf_u64(p, g_dma_ptr); p = buf_str(p, "\n");
    p = buf_str(p, "air_model=Sparrow2-Internal-SDR\n");
    p = buf_str(p, "air_sw=s2-ap-hook-b4\n");
    p = buf_str(p, "air_hw=Sparrow2-RXDFE\n");
    p = buf_str(p, "hold=");      p = buf_u64(p, g_search_hold); p = buf_str(p, "\n");
    p = buf_str(p, "gain_db=");   p = buf_u64(p, g_gain_db);     p = buf_str(p, "\n");
    p = buf_str(p, "slow_dc=");   p = buf_u64(p, g_slow_dc);     p = buf_str(p, "\n");
    p = buf_str(p, "scan_mask="); p = buf_str(p, g_scan_mask_hex);     p = buf_str(p, "\n");
    odji_write_atomic("analog.status.tmp", "analog.status", buf, (size_t)(p - buf));
}

/* ---- Single register read through the AP hook (CMD_R32) ---- */
static int s2_r32(int fd, u32 addr, u32 *out)
{
    struct odji_rsp rsp;
    u32 val = 0u;
    if (s2_cmd(fd, CMD_R32, addr, 1u, 0u, 0u, &rsp, &val, sizeof(val), 2000) != 0) return -1;
    *out = val;
    return 0;
}

/* ---- gate-scan: sample the receiver across the receive cycle --------------------
 * The registers are only meaningful right after a capture, so sampling runs from the
 * capture loop (one line per window) instead of blocking it.  A flat ~507 ms pattern
 * with a deep low third is the "dead third"; a DMA pointer that reads 0 is the stall. */
static u32  g_gate_left = 0u;
static u64  g_gate_t0 = 0u;
static char g_gate_buf[32768];
static char *g_gate_pos = g_gate_buf;

static void gate_scan_start(u32 n)
{
    if (n == 0u) n = 120u;
    if (n > 300u) n = 300u;
    g_gate_left = n;
    g_gate_t0 = now_us();
    g_gate_pos = g_gate_buf;
    g_gate_pos = buf_str(g_gate_pos,
        "# t_ms c0 c1 c2 c3 c3hi dma\n");
}

static void gate_scan_tick(int fd)
{
    if (g_gate_left == 0u) return;
    static const u32 addr[6] = {
        0x52041018u, 0x52042018u, 0x52043018u, 0x52044018u, 0x5204401cu, 0x5002005cu
    };
    u32 v[6];
    for (int i = 0; i < 6; i++) { v[i] = 0u; s2_r32(fd, addr[i], &v[i]); }
    char *p = g_gate_pos;
    p = buf_u64(p, (now_us() - g_gate_t0) / 1000u);
    for (int i = 0; i < 6; i++) { p = buf_str(p, " "); p = buf_u64(p, v[i]); }
    p = buf_str(p, "\n");
    g_gate_pos = p;
    g_gate_left--;
    if (g_gate_left == 0u)
        odji_write_atomic("gate-scan.tmp", "gate-scan.txt",
                          g_gate_buf, (size_t)(g_gate_pos - g_gate_buf));
}

/* ---- slot-watch: L1C2 per-slot receive-window counters ---------------------
 * Sample the AP-bus L1C DTCM mapping (0x71200000 + local offset, NOT AP's
 * own 0x20000000 SRAM) for slot 0's f18/f1a, status halfword (+0x006e), and
 * mode byte (+0x70a0) once per analog loop.  Read-only. */
static u32  g_slot_left = 0u;
static u64  g_slot_t0 = 0u;
static char g_slot_buf[32768];
static char *g_slot_pos = g_slot_buf;

static void slot_watch_start(u32 n)
{
    if (n == 0u) n = 300u;
    if (n > 600u) n = 600u;
    g_slot_left = n;
    g_slot_t0 = now_us();
    g_slot_pos = g_slot_buf;
    g_slot_pos = buf_str(g_slot_pos, "# t_ms f18 f1a status mode\n");
}

static void slot_watch_tick(int fd)
{
    if (g_slot_left == 0u) return;
    u32 f18f1a = 0u, st = 0u, mode = 0u;
    s2_r32(fd, 0x7124c3a0u, &f18f1a);   /* AP-bus L1C DTCM slot 0: f18 (u16), f1a (u16) */
    s2_r32(fd, 0x7120006cu, &st);       /* 0x7120006e is the high half */
    s2_r32(fd, 0x712070a0u, &mode);
    char *p = g_slot_pos;
    p = buf_u64(p, (now_us() - g_slot_t0) / 1000u);
    p = buf_str(p, " "); p = buf_u64(p, f18f1a & 0xffffu);
    p = buf_str(p, " "); p = buf_u64(p, (f18f1a >> 16) & 0xffffu);
    p = buf_str(p, " "); p = buf_u64(p, (st >> 16) & 0xffffu);
    p = buf_str(p, " "); p = buf_u64(p, mode & 0xffu);
    p = buf_str(p, "\n");
    g_slot_pos = p;
    if (--g_slot_left == 0u)
        odji_write_atomic("slot-watch.tmp", "slot-watch.txt",
                          g_slot_buf, (size_t)(g_slot_pos - g_slot_buf));
}

/* ---- Capture-stall watchdog -------------------------------------------------
 * The RX-dump DMA write pointer (0x5002005c) drops to 0 and stays there when the
 * capture path wedges.  Detection is cheap; recovery is a best effort because a wedged
 * dump engine usually needs the full bring-up.  Returns 1 when the pointer has read 0
 * for three checks in a row. */
static int stall_check(int fd)
{
    u32 ptr = 0u;
    g_stall_checks++;
    if (s2_r32(fd, 0x5002005cu, &ptr) != 0) return 0;
    g_dma_ptr = ptr;
    if (ptr == 0u) {
        if (g_stall_hits < 8u) g_stall_hits++;
    } else {
        g_stall_hits = 0u;
        g_stall = 0u;
    }
    return (g_stall_hits >= 3u);
}

/* ---- Unroll wrapped circular DMA snapshot in-place if needed ---- */
static void unroll_iq_buf(u32 nbytes, u32 st_reg)
{
    if ((st_reg & 1u) == 0u || nbytes < 16u) return;
    u32 base_dst = 0x731d8000u;
    if (st_reg <= base_dst) return;
    u32 off = (st_reg - base_dst) & ~7u;
    if (off == 0u || off >= nbytes) return;
    /* Shift via spare half of g_demod_iq or chunked temp swap in stack? Rotate cleanly in 4 KiB blocks */
    static u8 rot_tmp[0x001e0000u];
    u32 tail = nbytes - off;
    const u8 *src = g_iq_buf;
    for (u32 i = 0; i < tail; i++) rot_tmp[i] = src[off + i];
    for (u32 i = 0; i < off; i++)  rot_tmp[tail + i] = src[i];
    for (u32 i = 0; i < nbytes; i++) g_iq_buf[i] = rot_tmp[i];
}

/* ---- Antenna scan, route helpers and alternative demod front-ends ---- */

/* RMS x10 of one lane in a 2x2 int16 capture (8 bytes per sample pair). */
static u32 chain_rms_x10(const u8 *raw, u32 nbytes, u32 word)
{
    u32 npairs = nbytes / 8u;
    if (npairs < 256u) return 0u;
    /* Use the last quarter: ring priming/stale single-lane data sits earlier. */
    u32 n = npairs / 4u;
    u32 start = npairs - n;
    if (n == 0u) return 0u;
    if (n > 8192u) n = 8192u;
    const s16 *s = (const s16 *)raw;
    s64 si = 0, sq = 0;
    for (u32 k = start; k < start + n; k++) {
        si += s[4u * k + word * 2u + 0u];
        sq += s[4u * k + word * 2u + 1u];
    }
    s32 mi = (s32)(si / (s64)n), mq = (s32)(sq / (s64)n);
    u64 e = 0;
    for (u32 k = start; k < start + n; k++) {
        s32 di = (s32)s[4u * k + word * 2u + 0u] - mi;
        s32 dq = (s32)s[4u * k + word * 2u + 1u] - mq;
        e += (u64)((s64)di * di + (s64)dq * dq);
    }
    return isqrt64(e * 100ULL / n);
}

/* Probe each available RXDFE chain at the current frequency and return the
 * strongest single-chain mask.  The caller then uses it as the AUTO choice. */
static u32 ant_scan(int fd, u32 freq_mhz, u32 *out_word, u32 *out_rms)
{
    struct odji_rsp rsp;
    u32 masks[8];
    int n = odji_ant_scan_masks(g_target_g3, masks, 8);
    u32 best_mask = 0u, best_rms = 0u;

    /* Fast path: when every probed chain is ANT2/ANT3, one CMD_SCAN_CH capture
     * (the M7 computes both RMS values) replaces up to four captures per chain
     * plus the bandwidth settle.  G3's RX0/RX1 masks fall through to the loop. */
    if (odji_ant_scan_is_23(masks, n)) {
        u32 nf = mhz_to_nf(freq_mhz);
        u32 res[8] = {0};
        if (nf != 0u &&
            s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 4000) == 0 &&
            rsp.status == 0u) {
            u32 r2 = res[4] / 10u;   /* rms_x100 -> rms_x10 */
            u32 r3 = res[6] / 10u;
            g_ant_scan_n = 0u;
            for (int i = 0; i < n; i++) {
                u32 r = (masks[i] == 0x04u) ? r2 : r3;
                if (g_ant_scan_n < 8u) {
                    g_ant_scan_mask[g_ant_scan_n] = masks[i];
                    g_ant_scan_rms[g_ant_scan_n++] = r;
                }
                if (r > best_rms) { best_rms = r; best_mask = masks[i]; }
            }
            if (best_mask == 0u) best_mask = 0x04u;
            if (out_word) *out_word = 0u;
            if (out_rms)  *out_rms  = best_rms;
            return best_mask;
        }
    }

    u32 bw = 0u;
    s2_cmd(fd, CMD_SET_BW_EX, 4u, BW_EX_MAGIC, 0, 0, &rsp, &bw, 4u, 3000);
    sleep_ms(50); /* let RFIC/AGC settle after the bandwidth change */

    g_ant_scan_n = 0u;
    for (int i = 0; i < n; i++) {
        u32 vals[4];
        int nv = 0;
        u32 first_rms = 0u;
        /* The stock RF duty cycle is ~51 ms on / ~60 ms off; retry so a short
         * capture does not land entirely in the off window.  The first capture
         * after a mask change also absorbs the AGC/RFIC transient, so it is
         * only a fallback. */
        for (int tries = 0; tries < 4; tries++) {
            if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, masks[i], 0xffffu,
                       &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) != 0) {
                break;
            }
            /* A single-chain mask lands in lane 0; lane 1 may hold stale
             * pair-capture data, so do not let it win the scan. */
            u32 r = chain_rms_x10(g_iq_buf, rsp.len, 0u);
            if (tries == 0) first_rms = r;
            else if (nv < 4) vals[nv++] = r;
            sleep_ms(50);
        }
        /* A strong VTX can produce saturated outliers (e.g. 15000) and the
         * stock duty cycle can produce off-window noise (e.g. 30).  Use the
         * median of the plausible values instead of the maximum. */
        u32 valid[4];
        int nvalid = 0;
        for (int k = 0; k < nv; k++) {
            if (vals[k] >= 100u && vals[k] <= 8000u) valid[nvalid++] = vals[k];
        }
        u32 rms = 0u;
        if (nvalid > 0) {
            for (int a = 1; a < nvalid; a++) {
                u32 v = valid[a];
                int b = a - 1;
                while (b >= 0 && valid[b] > v) { valid[b + 1] = valid[b]; b--; }
                valid[b + 1] = v;
            }
            rms = valid[nvalid / 2];
        } else if (nv > 0) {
            rms = vals[0];
            for (int k = 1; k < nv; k++) if (vals[k] > rms) rms = vals[k];
        } else {
            rms = first_rms;
        }
        if (g_ant_scan_n < 8u) {
            g_ant_scan_mask[g_ant_scan_n] = masks[i];
            g_ant_scan_rms[g_ant_scan_n++] = rms;
        }
        if (rms > best_rms) { best_rms = rms; best_mask = masks[i]; }
    }
    if (best_mask == 0u) best_mask = g_target_g3 ? 0x04u : 0x04u;
    if (out_word) *out_word = 0u;
    if (out_rms)  *out_rms  = best_rms;
    return best_mask;
}

/* Full antenna survey: every single RXDFE chain plus every capturable 2-chain
 * pair.  For pairs it also reports the DC-removed lane powers, the normalized
 * cross-lane correlation and the 0/180-degree alignment sign.  Writes
 * /data/local/tmp/odji/ant-survey.csv so the host can diff runs. */
static void ant_survey(int fd, u32 freq)
{
    struct odji_rsp rsp;
    u32 bw = 0u;
    s2_cmd(fd, CMD_SET_BW_EX, 4u, BW_EX_MAGIC, 0, 0, &rsp, &bw, 4u, 3000);
    sleep_ms(50); /* let RFIC/AGC settle after the bandwidth change */

    g_survey_n = 0u;
    g_survey_best_mask = 0u;
    g_survey_best_rms = 0u;

    u32 singles[8], pairs[8];
    int ns = odji_ant_scan_masks(g_target_g3, singles, 8);
    int np = odji_ant_pair_masks(g_target_g3, pairs, 8);

    typedef struct { u32 r0, r1, rmax; s32 corr, sign; } ant_cand_t;

    for (int pass = 0; pass < 2; pass++) {
        int count = pass ? np : ns;
        const u32 *list = pass ? pairs : singles;
        for (int i = 0; i < count; i++) {
            ant_cand_t cand[4];
            ant_cand_t warm = { 0u, 0u, 0u, 0, 0 };
            int nc = 0;
            /* Retry short captures so the stock ~51/60 ms RF duty cycle cannot
             * hide a chain.  The first capture after a mask change absorbs the
             * AGC/RFIC transient and is only used as a fallback. */
            for (int tries = 0; tries < 4; tries++) {
                if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, list[i], 0xffffu,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) != 0) {
                    break;
                }
                if (rsp.len < 4096u) { sleep_ms(50); continue; }
                u32 r0 = chain_rms_x10(g_iq_buf, rsp.len, 0u);
                u32 r1 = pass ? chain_rms_x10(g_iq_buf, rsp.len, 1u) : 0u;
                s32 corr = 0, sign = 0;
                if (pass) {
                    uint64_t p0 = 0, p1 = 0;
                    int64_t dot = 0;
                    int sgn = 1;
                    odji_pair_stats((const int16_t *)g_iq_buf, rsp.len / 8u,
                                    &p0, &p1, &dot, &sgn);
                    sign = sgn;
                    if (p0 && p1) {
                        u32 q0 = isqrt64(p0);
                        u32 q1 = isqrt64(p1);
                        uint64_t den = (uint64_t)q0 * (uint64_t)q1;
                        if (den) {
                            int64_t c = (dot * 1000) / (int64_t)den;
                            if (c > 1000) c = 1000;
                            if (c < -1000) c = -1000;
                            corr = (s32)c;
                        }
                    }
                }
                u32 rmax = r1 > r0 ? r1 : r0;
                ant_cand_t c = { r0, r1, rmax, corr, sign };
                if (tries == 0) warm = c;
                else if (nc < 4) cand[nc++] = c;
                sleep_ms(50);
            }
            /* Pick the median plausible attempt.  Saturated (strong VTX) and
             * off-window (duty-cycle) outliers are rejected. */
            ant_cand_t pick = warm;
            if (nc > 0) {
                int idx[4], ni = 0;
                for (int k = 0; k < nc; k++) {
                    if (cand[k].rmax >= 100u && cand[k].rmax <= 8000u) idx[ni++] = k;
                }
                if (ni > 0) {
                    for (int a = 1; a < ni; a++) {
                        int v = idx[a];
                        int b = a - 1;
                        while (b >= 0 && cand[idx[b]].rmax > cand[v].rmax) {
                            idx[b + 1] = idx[b];
                            b--;
                        }
                        idx[b + 1] = v;
                    }
                    pick = cand[idx[ni / 2]];
                } else {
                    pick = cand[0];
                    for (int k = 1; k < nc; k++) if (cand[k].rmax > pick.rmax) pick = cand[k];
                }
            }
            u32 best0 = pick.r0, best1 = pick.r1, best_max = pick.rmax;
            s32 best_corr = pick.corr, best_sign = pick.sign;
            if (g_survey_n < ANT_SURVEY_MAX) {
                u32 k = g_survey_n++;
                g_survey_mask[k] = list[i];
                g_survey_kind[k] = pass ? 1u : 0u;
                g_survey_rms0[k] = best0;
                g_survey_rms1[k] = best1;
                g_survey_corr[k] = best_corr;
                g_survey_sign[k] = best_sign;
                if (best_max > g_survey_best_rms) {
                    g_survey_best_rms = best_max;
                    g_survey_best_mask = list[i];
                }
            }
        }
    }

    static char csv[2048];
    char *p = csv;
    p = buf_str(p, "# ODJI antenna survey freq=");
    p = buf_u64(p, freq);
    p = buf_str(p, " target=");
    p = buf_str(p, g_target_g3 ? "g3" : "n3");
    p = buf_str(p, "\nmask,kind,rms0,rms1,corr_permille,sign\n");
    for (u32 i = 0; i < g_survey_n; i++) {
        p = buf_str(p, "0x"); p = buf_hex16(p, g_survey_mask[i]);
        p = buf_str(p, g_survey_kind[i] ? ",pair," : ",single,");
        p = buf_u64(p, g_survey_rms0[i]); p = buf_str(p, ",");
        p = buf_u64(p, g_survey_rms1[i]); p = buf_str(p, ",");
        p = buf_s64(p, g_survey_corr[i]); p = buf_str(p, ",");
        p = buf_s64(p, g_survey_sign[i]); p = buf_str(p, "\n");
    }
    odji_write_atomic("ant-survey.tmp", "ant-survey.csv",
                      csv, (size_t)(p - csv));
}

static void resolve_ant(void)
{
    if (g_ant_mode == ODJI_ANT_AUTO) {
        g_ant_mask = g_ant_auto_mask;
        g_ant_word = g_ant_auto_word;
    } else if (g_ant_mode == ODJI_ANT_DIV) {
        g_ant_mask = odji_ant_mask_for(ODJI_ANT_DIV, g_target_g3);
        g_ant_word = 0u; /* per-frame selection */
    } else {
        g_ant_mask = odji_ant_mask_for(g_ant_mode, g_target_g3);
        g_ant_word = odji_ant_word_for(g_ant_mode);
    }
}

/* Choose using modulation quality before amplitude. Never compare against
 * the stale upper half of a single-chain capture. */
static int choose_pair(const int16_t *iq, u32 pairs, u32 rms0, u32 rms1)
{
    g_quality0 = odji_iq_quality(iq, pairs, 0);
    g_quality1 = odji_iq_quality(iq, pairs, 1);
    int previous = g_rx_lane;
    g_rx_lane = odji_select_lane(&g_rx, g_quality0, g_quality1, rms0, rms1, pairs);
    if (previous >= 0 && previous != g_rx_lane) g_demod.seq_valid = 0;
    return g_rx_lane;
}

static int probe_pair(int fd)
{
    struct odji_rsp rsp;
    int rc = s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x0003c000u, g_ant_mask, 0xffffu,
                    &rsp, g_iq_buf, sizeof(g_iq_buf), 3000);
    if (rc || rsp.len < 256u * 8u) {
        g_quality0 = g_quality1 = -1;
        g_demod.seq_valid = 0;
        g_rx.votes = 0;
        /* After a partial transfer we cannot assume a clean message boundary.
         * Only a fully consumed short probe may reuse the previous lane. */
        if (rc) return -1;
        return g_rx.lane_valid ? g_rx.lane : (int)g_ant_word;
    }
    return choose_pair((const int16_t *)g_iq_buf, rsp.len / 8u,
                       chain_rms_x10(g_iq_buf, rsp.len, 0), chain_rms_x10(g_iq_buf, rsp.len, 1));
}

/* Reuse normal video windows for AUTO. A stable stream keeps its antenna.
 * On sustained loss rotate once, then leave time to acquire on that mask. */
static void auto_receive_tick(u64 now)
{
    if (g_ant_mode != ODJI_ANT_AUTO || g_route == ODJI_ROUTE_RAW ||
        !odji_auto_advance(&g_rx, now)) return;
    u32 masks[4];
    int n = odji_ant_scan_masks(g_target_g3, masks, 4);
    int i = 0;
    while (i < n && masks[i] != g_ant_auto_mask) i++;
    if (n < 1) return;
    g_ant_auto_mask = masks[i + 1 < n ? i + 1 : 0];
    g_ant_auto_word = 0;
    resolve_ant();
    g_demod_inited = 0; /* never join samples from different chains */
    g_last_hsync = g_last_cvbs = 0;
}

static s32 phase_rms_to_dbm(u32 rms_x10)
{
    s32 dbm = -112 + approx_20log10(rms_x10 + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* HOST8 route: int8 I/Q from CMD_IQ_STREAM_I8, demodulated on the E3T. */
static s32 process_i8_frame(const u8 *raw, u32 nbytes, u32 *out_hsync, int *out_cvbs_ok)
{
    u32 npairs = nbytes / 2u;
    if (npairs < 512u) {
        if (out_hsync) *out_hsync = 0u;
        if (out_cvbs_ok) *out_cvbs_ok = 0;
        return -110;
    }
    const s8 *s = (const s8 *)raw;
    u32 n = npairs > 8192u ? 8192u : npairs;
    s32 si = 0, sq = 0;
    for (u32 k = 0; k < n; k++) { si += s[2u * k]; sq += s[2u * k + 1u]; }
    s32 mi = si / (s32)n, mq = sq / (s32)n;
    u64 e = 0;
    for (u32 k = 0; k < n; k++) {
        s32 di = (s32)s[2u * k] - mi;
        s32 dq = (s32)s[2u * k + 1u] - mq;
        e += (u64)((s64)di * di + (s64)dq * dq);
    }
    u32 rms_x10 = isqrt64(e * 100ULL / n);

    if (!g_demod_inited || g_demod_rate != 7680000u) demod_init(7680000u);
    u32 h_before = g_demod.hsync_count;
    fm_cvbs_push_i8(&g_demod, s, npairs, ++g_demod_seq);
    u32 h_gain = g_demod.hsync_count - h_before;
    int cvbs_ok = h_gain >= 20u;
    if (out_cvbs_ok) *out_cvbs_ok = cvbs_ok;
    if (out_hsync) *out_hsync = g_demod.hsync_count > 100u ? 100u : g_demod.hsync_count;
    for (u32 k = 0; k < 512u && 8u * k < nbytes; k++) g_fm_scope[k] = s[8u * k];
    return phase_rms_to_dbm(rms_x10);
}

struct video_view {
    u32 freq, band, channel;
    s32 db;
};

static void publish_fields(const struct video_view *view, u32 count)
{
    if (!count) return;
    u64 now = now_us();
    odji_rx_tick(&g_rx, now);
    odji_rx_field(&g_rx, now, count);
    u32 score = g_demod.hsync_count > 100u ? 100u : g_demod.hsync_count;
    if (render_canvas(1u, view->freq, BAND_NAMES[view->band], view->channel,
                      view->db, (u32)g_ant_mode, score, g_rx.fields, 1) == 0)
        odji_rx_published(&g_rx, now_us());
}

static void phase_field_ready(void *context)
{
#ifdef ODJI_PROFILE
    u64 start = now_us();
#endif
    publish_fields((const struct video_view *)context, 1u);
#ifdef ODJI_PROFILE
    g_prof_stream_canvas_us += now_us() - start;
#endif
}

/* AP8 LOW drains the same response incrementally. A field is published
 * immediately on V-sync, before more samples can overwrite its pixels.
 * NORMAL keeps one decode/publish opportunity per full response. */
static int receive_phase(int fd, u32 word, struct odji_rsp *rsp, struct video_view *view,
                         u32 *hsync, int *cvbs_ok)
{
    const int half = g_bw_code == 3u || g_phase_decim;
    const u32 rate = half ? 7680000u : 15360000u;
    const u32 request = odji_ap8_block(0, half);
    const u32 block = odji_ap8_block(g_low_latency, half);
    const u32 flags = (word & 1u) | (g_phase_decim ? 0x1000000u : 0u);
#ifdef ODJI_PROFILE
    u64 start = now_us();
#endif
    if (s2_begin_reply(fd, CMD_IQ_DEMOD_S8, request, g_ant_mask, g_bw_code,
                       flags, rsp, 4000) != 0 || !rsp->len || rsp->len > request)
        return -1;
    if (!g_demod_inited || g_demod_rate != rate) demod_init(rate);
    u32 h_before = g_demod.hsync_count;
    for (u32 pos = 0; pos < rsp->len; ) {
        u32 n = rsp->len - pos;
        if (n > block) n = block;
        if (bulk_read_exact(fd, g_iq_buf, n, 4000) != 0) return -1;
#ifdef ODJI_PROFILE
        g_prof_usb_us += now_us() - start;
#endif
        const s8 *ph = (const s8 *)g_iq_buf;
        if (n >= 512u) {
            u32 count = n > 8192u ? 8192u : n;
            u64 power = 0;
            for (u32 k = 0; k < count; k++) power += (u64)((s32)ph[k] * ph[k]);
            view->db = phase_rms_to_dbm(isqrt64(power * 100u / count));
            for (u32 k = 0; k < 512u && 4u * k < n; k++) g_fm_scope[k] = ph[4u * k];
        }
        fm_cvbs_push_phase_stream(&g_demod, ph, n, ++g_demod_seq,
                                  g_low_latency ? phase_field_ready : 0, view);
        pos += n;
#ifdef ODJI_PROFILE
        start = now_us();
#endif
    }
    *hsync = g_demod.hsync_count > 100u ? 100u : g_demod.hsync_count;
    *cvbs_ok = g_demod.hsync_count - h_before >= 20u;
    return 0;
}

/* ---- Process live I/Q buffer: FFT + Waterfall + FM Discriminator + FM-CVBS Video + RSSI ---- */
static s32 process_iq_frame(const u8 *raw, u32 nbytes, int pair_capture, int force_chain,
                            int combine, u32 wrap_off, u32 *out_hsync, int *out_cvbs_ok)
{
    u32 npairs = nbytes / 8u;
    if (npairs < 512u) {
        if (out_hsync) *out_hsync = 0;
        if (out_cvbs_ok) *out_cvbs_ok = 0;
        return -110;
    }
    /* A circular DMA snapshot is read as two contiguous, time-ordered segments
     * (raw+wrap_off .. end, then raw .. wrap_off) instead of rotating the whole
     * 1.9 MB buffer first.  wrap_off == 0 makes the second segment empty. */
    u32 seg1_pairs;
    u32 seg0_pairs = iq_seg_pairs(nbytes, wrap_off, &seg1_pairs);
    const s16 *seg0 = (const s16 *)(raw + wrap_off);
    const s16 *seg1 = (const s16 *)raw;

    /* Measure RMS & DC on first 4096 samples */
    u32 n_meas = npairs < 4096u ? npairs : 4096u;
    s64 si2 = 0, sq2 = 0, si3 = 0, sq3 = 0;
    {
        u32 take = seg0_pairs < n_meas ? seg0_pairs : n_meas;
        for (u32 k = 0; k < take; k++) {
            si2 += seg0[4u * k + 0u]; sq2 += seg0[4u * k + 1u];
            si3 += seg0[4u * k + 2u]; sq3 += seg0[4u * k + 3u];
        }
        for (u32 k = 0; k < n_meas - take; k++) {
            si2 += seg1[4u * k + 0u]; sq2 += seg1[4u * k + 1u];
            si3 += seg1[4u * k + 2u]; sq3 += seg1[4u * k + 3u];
        }
    }
    s32 mi2 = (s32)(si2 / (s64)n_meas), mq2 = (s32)(sq2 / (s64)n_meas);
    s32 mi3 = (s32)(si3 / (s64)n_meas), mq3 = (s32)(sq3 / (s64)n_meas);
    u64 e2 = 0, e3 = 0;
    {
        u32 take = seg0_pairs < n_meas ? seg0_pairs : n_meas;
        for (u32 k = 0; k < take; k++) {
            s32 di2 = seg0[4u * k + 0u] - mi2, dq2 = seg0[4u * k + 1u] - mq2;
            s32 di3 = seg0[4u * k + 2u] - mi3, dq3 = seg0[4u * k + 3u] - mq3;
            e2 += (u64)((s64)di2 * di2 + (s64)dq2 * dq2);
            e3 += (u64)((s64)di3 * di3 + (s64)dq3 * dq3);
        }
        for (u32 k = 0; k < n_meas - take; k++) {
            s32 di2 = seg1[4u * k + 0u] - mi2, dq2 = seg1[4u * k + 1u] - mq2;
            s32 di3 = seg1[4u * k + 2u] - mi3, dq3 = seg1[4u * k + 3u] - mq3;
            e2 += (u64)((s64)di2 * di2 + (s64)dq2 * dq2);
            e3 += (u64)((s64)di3 * di3 + (s64)dq3 * dq3);
        }
    }
    u32 rms2 = isqrt64(e2 * 100ULL / n_meas); /* x10 */
    u32 rms3 = isqrt64(e3 * 100ULL / n_meas);
    int selected = force_chain == 1;
    if (pair_capture && (force_chain < 0 || g_ant_mode == ODJI_ANT_MRC)) {
        /* Prefer the newest contiguous tail of a wrapped DMA snapshot. */
        int tail = seg1_pairs >= 8192u || seg1_pairs > seg0_pairs;
        selected = choose_pair(tail ? seg1 : seg0, tail ? seg1_pairs : seg0_pairs, rms2, rms3);
    }
    u32 use_a3 = pair_capture && selected;
    u32 off = (combine && pair_capture) ? 0u : (use_a3 ? 2u : 0u);
    s32 mi = use_a3 ? mi3 : mi2, mq = use_a3 ? mq3 : mq2;
    u32 rms_x10 = (combine && pair_capture) ? (rms2 > rms3 ? rms2 : rms3)
                                            : (use_a3 ? rms3 : rms2);

    /* Run real-time FM-CVBS demodulator on single-antenna un-duplicated 15.36 MSPS stream */
    int cvbs_ok = 0;
    if (npairs <= 245760u && rms_x10 >= 800u) {
        if (!g_demod_inited || g_demod_rate != 15360000u) demod_init(15360000u);
        u32 h_before = g_demod.hsync_count;
        fm_cvbs_reset_line(&g_demod);
        if (combine && pair_capture) {
            if (g_ant_mode == ODJI_ANT_MRC) {
                g_rx_lane = odji_mrc_i16_selected((const int16_t *)raw, npairs, selected, g_demod_iq);
                if (g_rx_lane < 2) rms_x10 = g_rx_lane == 1 ? rms3 : rms2;
            } else {
                int sign = odji_combine_sign((const int16_t *)raw,
                                             npairs > 8192u ? 8192u : npairs, NULL);
                odji_combine_i16((const int16_t *)raw, npairs, sign, g_demod_iq);
                g_rx_lane = 2;
            }
            fm_cvbs_process_i16(&g_demod, g_demod_iq, npairs);
        } else {
            /* A full-window mean is independent of ring order, but must use
             * the same antenna word as the two time-ordered decode spans. */
            const s16 *iq = (const s16 *)raw + off;
            s64 full_si = 0, full_sq = 0;
            for (u32 k = 0; k < npairs; k++) {
                full_si += iq[4u * k];
                full_sq += iq[4u * k + 1u];
            }
            s32 fmi = (s32)(full_si / (s64)npairs);
            s32 fmq = (s32)(full_sq / (s64)npairs);
            fm_cvbs_process_i16_strided(&g_demod, seg0 + off, seg0_pairs, 4u, fmi, fmq);
            if (seg1_pairs)
                fm_cvbs_process_i16_strided(&g_demod, seg1 + off, seg1_pairs, 4u, fmi, fmq);
        }
        u32 h_gain = g_demod.hsync_count - h_before;
        if (h_gain >= 20u) {
            cvbs_ok = 1;
        }
    }
    if (out_cvbs_ok) *out_cvbs_ok = cvbs_ok;

    /* While a video field is locked the canvas only shows the decoded picture,
     * so the spectrum/waterfall and the FM-scope preview are dead weight: skip
     * the FFT and the 2048-sample discriminator entirely. */
    if (!cvbs_ok) {
        /* Averaged 256-point FFT across up to 16 non-overlapping blocks */
        u32 nblks = npairs / 256u;
        if (nblks > 16u) nblks = 16u;
        u64 psd_acc[256];
        mset(psd_acc, 0, sizeof(psd_acc));
        for (u32 b = 0; b < nblks; b++) {
            s32 re[256], im[256];
            for (u32 k = 0; k < 256u; k++) {
                u32 idx = b * 256u + k;
                /* Hann window: (1 - cos(2*pi*k/256))/2 */
                s32 w = (32768 - (s32)lut_cos(k)) >> 1; /* 0..32767 */
                re[k] = (((s32)iq_s16_at(raw, nbytes, wrap_off, idx, off)     - mi) * w) >> 11;
                im[k] = (((s32)iq_s16_at(raw, nbytes, wrap_off, idx, off + 1u) - mq) * w) >> 11;
            }
            fft256(re, im);
            for (u32 k = 0; k < 256u; k++) {
                u32 sk = (k + 128u) & 255u; /* fftshift */
                psd_acc[sk] += (u64)((s64)re[k] * re[k] + (s64)im[k] * im[k]);
            }
        }
        for (u32 k = 0; k < 256u; k++) {
            u64 pavg = psd_acc[k] / (nblks ? nblks : 1u);
            u32 mag  = isqrt64(pavg);
            u32 db   = (u32)approx_20log10(mag + 1u);
            if (db > 100u) db = 100u;
            g_psd_db[k] = db;
            if (db > g_psd_peak[k]) g_psd_peak[k] = db;
            else if (g_psd_peak[k] > 0) g_psd_peak[k]--;
            u32 wf = (db * 255u) / 85u;
            g_waterfall[g_wf_row][k] = (u8)(wf > 255u ? 255u : wf);
        }
        g_wf_row = (g_wf_row + 1u) % 120u;
    }

    if (out_hsync) {
        if (cvbs_ok) {
            u32 sc = g_demod.hsync_count > 100u ? 100u : g_demod.hsync_count;
            *out_hsync = sc;
        } else {
            /* Fast FM discriminator over 2048 samples -> 512-pt decimated baseband
             * scope + H-sync score (fallback when no full video field is locked). */
            u32 n_fm = npairs < 2048u ? npairs : 2048u;
            s32 pi = iq_s16_at(raw, nbytes, wrap_off, 0u, off) - mi;
            s32 pq = iq_s16_at(raw, nbytes, wrap_off, 0u, off + 1u) - mq;
            u32 sync_dips = 0;
            for (u32 k = 1u; k < n_fm; k++) {
                s32 ci = iq_s16_at(raw, nbytes, wrap_off, k, off) - mi;
                s32 cq = iq_s16_at(raw, nbytes, wrap_off, k, off + 1u) - mq;
                s32 f  = fast_fm_discrim(pi, pq, ci, cq);
                pi = ci; pq = cq;
                if (f < -75) sync_dips++;
                if ((k & 3u) == 0u && (k >> 2) < 512u) g_fm_scope[k >> 2] = (s8)f;
            }
            u32 sc = (sync_dips * 100u) / 160u;
            *out_hsync = sc > 100u ? 100u : sc;
        }
    }

    /* Calibrated dBm estimate: rms_x10=30 (rms=3.0 noise floor) -> ~-102 dBm, rms=1000 -> -52 dBm */
    s32 dbm = -112 + approx_20log10(rms_x10 + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* ---- Live hardware 5.8 GHz channel scan (common=A,B,E,F,R,H | all=all 11 bands) ---- */
static u32 run_live_scan(int fd, int scan_all, u32 *out_best_b, u32 *out_best_c, s32 *out_best_db)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    u32 held_before = g_search_hold;
    if (held_before) {
        u32 hres[4] = {0};
        s2_cmd(fd, CMD_SEARCH_HOLD, 0u, 0u, 0u, 0u, &rsp, hres, sizeof(hres), 3000);
    }
    /* Set 10 MHz BW (bw=4, 15.36 MSPS) for optimal 8 MHz analog channel selectivity */
    s2_cmd(fd, CMD_SET_BW_EX, 4u, BW_EX_MAGIC, 0, 0, &rsp, &rb, 4u, 3000);

    mset(g_scan_rms, 0, sizeof(g_scan_rms));
    mset(g_scan_db,  0, sizeof(g_scan_db));
    mset(g_scan_hit, 0, sizeof(g_scan_hit));

    static char report[8192];
    char *rp = report;
    rp = buf_str(rp, "# ODJI Sparrow2 Live 5 GHz Hardware Channel Scan\n");
    rp = buf_str(rp, "# band ch freq_mhz nf_hex rms2 rms3 pk2 pk3 est_dbm hit\n");

    u32 scanned = 0;
    u32 rms_list[88];
    u32 best_rms = 0, best_b = 4, best_c = 4;
    s32 best_db = -110;

    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue; /* common: A,B,E,F,R + H */
        for (u32 c = 0; c < 8u; c++) {
            u32 mhz = BAND_FREQ[b][c];
            u32 nf  = mhz_to_nf(mhz);
            if (nf == 0u) continue;
            u32 res[8] = {0};
            if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 4000) != 0)
                continue;
            u32 rms = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            s32 dbm = -112 + approx_20log10((rms / 10u) + 1u) - 10;
            if (dbm < -115) dbm = -115;
            if (dbm > -20)  dbm = -20;
            g_scan_rms[b][c] = rms;
            g_scan_db[b][c]  = dbm;
            if (scanned < 88u) rms_list[scanned] = rms;
            scanned++;
            if (rms > best_rms) { best_rms = rms; best_b = b; best_c = c; best_db = dbm; }
        }
    }

    /* Simple bubble sort to find median noise floor RMS */
    for (u32 i = 0; i < scanned; i++) {
        for (u32 j = i + 1; j < scanned; j++) {
            if (rms_list[j] < rms_list[i]) {
                u32 t = rms_list[i]; rms_list[i] = rms_list[j]; rms_list[j] = t;
            }
        }
    }
    u32 med_rms = scanned ? rms_list[scanned / 2u] : 350u;
    u32 thresh  = med_rms * 2u + 400u; /* > +6 dB over median noise floor */

    u32 hits = 0;
    for (u32 b = 0; b < 11u; b++) {
        for (u32 c = 0; c < 8u; c++) {
            if (g_scan_rms[b][c] == 0u) continue;
            if (g_scan_rms[b][c] >= thresh) { g_scan_hit[b][c] = 1u; hits++; }
            u32 nf = mhz_to_nf(BAND_FREQ[b][c]);
            rp = buf_str(rp, BAND_NAMES[b]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, c + 1u);        rp = buf_str(rp, " ");
            rp = buf_u64(rp, BAND_FREQ[b][c]); rp = buf_str(rp, " 0x");
            rp = buf_hex16(rp, nf);          rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_rms[b][c] / 100u); rp = buf_str(rp, ".");
            if ((g_scan_rms[b][c] % 100u) < 10u) rp = buf_str(rp, "0");
            rp = buf_u64(rp, g_scan_rms[b][c] % 100u); rp = buf_str(rp, " ");
            rp = buf_s64(rp, g_scan_db[b][c]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_hit[b][c]); rp = buf_str(rp, "\n");
        }
    }
    update_scan_mask_hex();
    odji_write_atomic("scan-results.txt.tmp", "scan-results.txt", report, (size_t)(rp - report));

    if (out_best_b) *out_best_b = best_b;
    if (out_best_c) *out_best_c = best_c;
    if (out_best_db) *out_best_db = best_db;

    char summary[160], *sp = summary;
    sp = buf_str(sp, "SCAN DONE: ch="); sp = buf_u64(sp, scanned);
    sp = buf_str(sp, " hits="); sp = buf_u64(sp, hits);
    sp = buf_str(sp, " med_rms="); sp = buf_u64(sp, med_rms / 100u);
    sp = buf_str(sp, " best="); sp = buf_str(sp, BAND_NAMES[best_b]); sp = buf_u64(sp, best_c + 1u);
    sp = buf_str(sp, "("); sp = buf_u64(sp, BAND_FREQ[best_b][best_c]); sp = buf_str(sp, "MHz ");
    sp = buf_s64(sp, best_db); sp = buf_str(sp, "dBm) mask="); sp = buf_str(sp, g_scan_mask_hex);
    buf_str(sp, "\n");
    out_str(summary);
    if (held_before) {
        u32 hres[4] = {0};
        if (s2_cmd(fd, CMD_SEARCH_HOLD, 1u, 1u, 0u, 0u, &rsp, hres, sizeof(hres), 3000) != 0 ||
            rsp.status != 0u) {
            g_search_hold = 0u;
        }
    }
    return scanned;
}

/* ---- Restore stock O4 digital scanning (<100 ms, no die reboot!) ---- */
static void restore_digital_mode(int fd)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    s2_cmd(fd, CMD_RESTORE_DIGITAL, 0, 0, 0, 0, &rsp, &rb, 4u, 3000);
}

/* ---- Load persisted scan-results.txt so Raceband R1-R8 bars show immediately ---- */
static void load_saved_scan_results(void)
{
    static char buf[8192];
    char spath[ODJI_DIR_MAX + 32u];
    odji_path(spath, sizeof(spath), "scan-results.txt");
    s64 fd = sys_open(spath, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (line[0] && line[0] != '#') {
            int bi = -1;
            for (int b = 0; b < 11; b++) if (BAND_NAMES[b][0] == line[0]) { bi = b; break; }
            if (bi >= 0 && line[1] == ' ') {
                const char *p = line + 2;
                int ch = parse_dec(p);
                /* skip ch, freq, nf, rms -> parse est_dbm & hit */
                for (int f = 0; f < 4 && *p; f++) {
                    while (*p && *p != ' ') p++;
                    while (*p == ' ') p++;
                }
                s32 dbm = parse_dec(p);
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                int hit = parse_dec(p);
                if (ch >= 1 && ch <= 8) {
                    g_scan_db[bi][ch - 1] = dbm;
                    g_scan_hit[bi][ch - 1] = (u8)(hit ? 1 : 0);
                }
            }
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    update_scan_mask_hex();
}

/* ---- Main entry point ---- */
int c_main(int argc, char **argv)
{
    int latency_override = -1;
    int mode_scan_once = 0;
    int scan_all = 0;
    int mode_analog_test = 0;
    u32 test_freq = 5806u;
    u32 test_frames = 8u;
    const char *ppm_out = NULL;

    for (int i = 1; i < argc; i++) {
        if (streq(argv[i], "--scan-once")) {
            mode_scan_once = 1;
            if (i + 1 < argc && streq(argv[i + 1], "all")) { scan_all = 1; i++; }
            else if (i + 1 < argc && streq(argv[i + 1], "common")) { scan_all = 0; i++; }
        } else if (streq(argv[i], "--analog") && i + 1 < argc) {
            mode_analog_test = 1;
            test_freq = (u32)parse_dec(argv[++i]);
        } else if (streq(argv[i], "--frames") && i + 1 < argc) {
            test_frames = (u32)parse_dec(argv[++i]);
        } else if (streq(argv[i], "--ppm") && i + 1 < argc) {
            ppm_out = argv[++i];
        } else if (streq(argv[i], "--route") && i + 1 < argc) {
            odji_route_t r = odji_route_parse(argv[++i]);
            if (r < ODJI_ROUTE_COUNT) g_route = r;
        } else if (streq(argv[i], "--ant") && i + 1 < argc) {
            odji_ant_mode_t a = odji_ant_parse(argv[++i]);
            if (a < ODJI_ANT_COUNT) g_ant_mode = a;
        } else if (streq(argv[i], "--target") && i + 1 < argc) {
            const char *t = argv[++i];
            g_target_g3 = (t[0] == 'g' || t[0] == 'G') ? 1 : 0;
        } else if (streq(argv[i], "--std") && i + 1 < argc) {
            const char *s = argv[++i];
            if (streq(s, "pal") || streq(s, "PAL")) g_std_sel = 2u;
            else if (streq(s, "ntsc") || streq(s, "NTSC")) g_std_sel = 1u;
            else g_std_sel = 0u;
        } else if (streq(argv[i], "--decim") && i + 1 < argc) {
            g_phase_decim = parse_dec(argv[++i]) ? 1u : 0u;
            if (g_phase_decim) g_bw_code = 4u;
        } else if (streq(argv[i], "--bw") && i + 1 < argc) {
            u32 v = (u32)parse_dec(argv[++i]);
            if (v < 3u || v > 5u) { err_str("Invalid bandwidth code\n"); return 2; }
            g_bw_code = v;
            if (v != 4u) g_phase_decim = 0;
        } else if (streq(argv[i], "--window") && i + 1 < argc) {
            s32 v = parse_dec(argv[++i]);
            g_iq_window = (v > 0) ? (u32)v : 0u;
        } else if (streq(argv[i], "--dir")) {
            if (i + 1 >= argc) {
                err_str("ERROR: --dir requires a path\n");
                return 2;
            }
            if (set_odji_dir(argv[++i]) != 0) {
                err_str("ERROR: invalid --dir path\n");
                return 2;
            }
        } else if (streq(argv[i], "--latency")) {
            if (++i >= argc || (!streq(argv[i], "low") && !streq(argv[i], "normal"))) {
                err_str("ERROR: --latency requires normal or low\n");
                return 2;
            }
            latency_override = streq(argv[i], "low");
        } else if (streq(argv[i], "--canvas-shm")) {
            g_canvas_shm_mode = 1;   /* POC 1.6: publish through the mmap, not the file */
        } else if (streq(argv[i], "--help") || streq(argv[i], "-h")) {
            out_str("Usage: s2_sdr_daemon [--daemon | --scan-once [common|all] | --analog <MHz> [--frames N] [--ppm file]]\n"
                    "       [--route host16|host8|ap8|raw] [--ant auto|ant2|ant3|rx0|rx1|mimo|div|combine|mrc] [--target n3|g3]\n"
                    "       [--std auto|ntsc|pal] [--decim 0|1] [--bw 3|4|5] [--window BYTES] [--dir <path>] [--canvas-shm] [--latency normal|low]\n");
            return 0;
        }
    }

    sys_mkdir(g_odji_dir, 0755);
    g_low_latency = startup_latency(latency_override);
    load_saved_scan_results();
    resolve_ant();

    int fd = open_sparrow2_bulk10();
    if (fd < 0) {
        err_str("ERROR: Sparrow2 2ca3:1020 usb0bulk10 not available (run s2_ap_bringup.py first)\n");
        return 1;
    }

    struct odji_rsp rsp;
    u32 pinfo[8] = {0};
    if (s2_cmd(fd, CMD_PING, 0, 0, 0, 0, &rsp, pinfo, sizeof(pinfo), 3000) != 0) {
        err_str("ERROR: Sparrow2 AP hook ping failed\n");
        close_sparrow2_bulk10(fd);
        return 1;
    }

    u64 t_start = now_us();

    /* Mode 1: One-shot live 5 GHz hardware channel scan + canvas snapshot */
    if (mode_scan_once) {
        u32 bb = 4, bc = 4; s32 bdb = -100;
        run_live_scan(fd, scan_all, &bb, &bc, &bdb);
        /* Tune to best channel and capture 1 live spectrum frame */
        u32 nf = mhz_to_nf(BAND_FREQ[bb][bc]);
        u32 tres[2] = {0};
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        u32 hsync = 0;
        int cvbs_ok = 0;
        if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x0003c000u, 0x0cu, 0xffffu,
                   &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0) {
            bdb = process_iq_frame(g_iq_buf, rsp.len, 1, -1, 0,
                                     iq_wrap_offset(rsp.status, rsp.len), &hsync, &cvbs_ok);
            g_last_hsync = hsync; g_last_cvbs = (u32)cvbs_ok;
        }
        render_canvas(1u, BAND_FREQ[bb][bc], BAND_NAMES[bb], bc + 1u, bdb, 0u, hsync, 1u, cvbs_ok);
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(bdb > -80 ? 1 : 0, bdb, 1u, (u32)((now_us() - t_start) / 1000000ULL));
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 2: Live analog RX test on a chosen frequency for N frames + optional PPM */
    if (mode_analog_test) {
        u32 nf = mhz_to_nf(test_freq);
        if (!nf) { err_str("ERROR: freq out of calibrated 5 GHz range\n"); close_sparrow2_bulk10(fd); return 2; }
        u32 rb = 0, tres[2] = {0};
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        s2_cmd(fd, CMD_SET_BW_EX, g_bw_code, BW_EX_MAGIC, 0, 0, &rsp, &rb, 4u, 3000);
        if (g_ant_mode == ODJI_ANT_AUTO) {
            u32 aw = 0u, ar = 0u;
            g_ant_auto_mask = ant_scan(fd, test_freq, &aw, &ar);
            g_ant_auto_word = aw;
            resolve_ant();
        }
        int pair = odji_ant_is_pair(g_ant_mode) ? 1 : 0;
        int force = (odji_ant_role_for(g_ant_mode) == ODJI_ANT_ROLE_DIV) ? -1 : 0;
        int comb  = (odji_ant_role_for(g_ant_mode) == ODJI_ANT_ROLE_COMBINE) ? 1 : 0;
        s32 dbm = -105; u32 hsync = 0; int cvbs_ok = 0;
        for (u32 f = 1u; f <= test_frames; f++) {
            s32 f_dbm = -110;
            for (int tries = 0; tries < 3; tries++) {
                if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, analog_iq_bytes(), g_ant_mask, 0xffffu,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0) {
                    u32 wrap_off = 0u;
                    if (comb) unroll_iq_buf(rsp.len, rsp.status);
                    else wrap_off = iq_wrap_offset(rsp.status, rsp.len);
                    f_dbm = process_iq_frame(g_iq_buf, rsp.len, pair, force, comb,
                                             wrap_off, &hsync, &cvbs_ok);
                    if (f_dbm > -75) break;
                }
                sleep_ms(35);
            }
            if (f_dbm > dbm || f == 1u) dbm = f_dbm;
            g_last_hsync = hsync; g_last_cvbs = (u32)cvbs_ok;
            render_canvas(1u, test_freq, "A", 4u, dbm, (u32)g_ant_mode, hsync, f, cvbs_ok);
        }
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(dbm > -80 ? 1 : 0, dbm, test_frames, (u32)((now_us() - t_start) / 1000000ULL));
        char msg[160], *mp = msg;
        mp = buf_str(mp, "ANALOG RX OK freq="); mp = buf_u64(mp, test_freq);
        mp = buf_str(mp, "MHz nf=0x"); mp = buf_hex16(mp, nf);
        mp = buf_str(mp, " frames="); mp = buf_u64(mp, test_frames);
        mp = buf_str(mp, " sig="); mp = buf_s64(mp, dbm);
        mp = buf_str(mp, "dBm hsync="); mp = buf_u64(mp, g_demod.hsync_count);
        mp = buf_str(mp, " vsync="); mp = buf_u64(mp, g_demod.vsync_count);
        mp = buf_str(mp, " cvbs="); mp = buf_u64(mp, (u64)cvbs_ok);
        buf_str(mp, "\n");
        out_str(msg);
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 3: Full continuous background daemon bridging menu.cmd + analog.cmd <-> Sparrow2 */
    out_str("s2_sdr_daemon online (Sparrow2 USB3 5GHz SDR <-> ODJI analog-menu)\n");
    int cur_mode = 0;      /* 0=digital, 1=analog */
    u32 cur_freq = 5806u;
    u32 cur_band = 4u;
    u32 cur_ch   = 5u;
    s32 cur_dbm  = -105;
    u32 frames   = 0u;
    u32 hsync    = 0u;
    u64 last_status_us = 0;
    size_t cmd_pos = 0u;

    char analog_cmd_path[ODJI_DIR_MAX + 32u];
    char menu_cmd_path[ODJI_DIR_MAX + 32u], bridge_path[ODJI_DIR_MAX + 32u];
    char analog_on_path[ODJI_DIR_MAX + 32u];
    odji_path(analog_cmd_path, sizeof(analog_cmd_path), "analog.cmd");
    odji_path(menu_cmd_path, sizeof(menu_cmd_path), "menu.cmd");
    odji_path(bridge_path, sizeof(bridge_path), "menu-bridge-on");
    odji_path(analog_on_path, sizeof(analog_on_path), "analog-on");

    /* Initialize cmd_pos to current end of analog.cmd so stale commands aren't
     * replayed.  Read to EOF: the file can exceed one buffer across sessions. */
    {
        static char tmpc[8192];
        s64 cfd = sys_open(analog_cmd_path, O_RDONLY, 0);
        if (cfd >= 0) {
            for (;;) {
                s64 n = sys_read((int)cfd, tmpc, sizeof(tmpc));
                if (n <= 0) break;
                cmd_pos += (size_t)n;
            }
            sys_close((int)cfd);
        }
    }
    write_analog_status(0, cur_dbm, 0u, 0u);

    for (;;) {
        /* 1. Check menu.cmd (from native "ODJI" sidebar entry via mod_menu_inject) */
        {
            char mbuf[64];
            s64 bridge = sys_open(bridge_path, O_RDONLY, 0);
            s64 mfd = bridge < 0 ? sys_open(menu_cmd_path, O_RDONLY, 0) : -1;
            if (bridge >= 0) sys_close((int)bridge);
            if (mfd >= 0) {
                s64 mn = sys_read((int)mfd, mbuf, sizeof(mbuf) - 1);
                sys_close((int)mfd);
                sys_unlink(menu_cmd_path);
                if (mn > 0) {
                    mbuf[mn] = 0;
                    if (starts_with(mbuf, "analog-off") || starts_with(mbuf, "analog-close")) {
                        sys_unlink(analog_on_path);
                    } else if (starts_with(mbuf, "analog") || starts_with(mbuf, "open")) {
                        s64 tfd = sys_open(analog_on_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                        if (tfd >= 0) sys_close((int)tfd);
                    } else if (starts_with(mbuf, "close")) {
                        sys_unlink(analog_on_path);
                    } else if (starts_with(mbuf, "status")) {
                        write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                            (u32)((now_us() - t_start) / 1000000ULL));
                    }
                }
            }
        }

        /* 2. Check analog.cmd for new lines */
        {
            static char cbuf[16384];
            s64 cfd = sys_open(analog_cmd_path, O_RDONLY, 0);
            if (cfd >= 0) {
                /* The log is append-only and can grow past one read. */
                s64 end = sc6(SYS_lseek, (u64)cfd, 0, 2, 0, 0, 0);
                if (end >= 0 && (size_t)end < cmd_pos) cmd_pos = 0;
                s64 cn = 0;
                if (end > (s64)cmd_pos && sc6(SYS_lseek, (u64)cfd, cmd_pos, 0, 0, 0, 0) >= 0)
                    cn = sys_read((int)cfd, cbuf, sizeof(cbuf) - 1);
                sys_close((int)cfd);
                if (cn > 0) {
                    cbuf[cn] = 0;
                    /* Leave a split final command for the next poll. */
                    size_t complete = (size_t)cn;
                    while (complete && cbuf[complete-1] != '\n' && cbuf[complete-1] != '\r') complete--;
                    if (!complete && cn == (s64)sizeof(cbuf)-1) cmd_pos = (size_t)end;
                    cbuf[complete] = 0;
                    char *line = cbuf;
                    while (*line) {
                        char *nl = line;
                        while (*nl && *nl != '\n' && *nl != '\r') nl++;
                        char saved = *nl;
                        *nl = 0;
                        if (starts_with(line, "set-mode analog")) {
                            /* Parse "set-mode analog band X ch N freq FFFF" */
                            const char *fp = line;
                            while (*fp && !starts_with(fp, "freq ")) fp++;
                            if (starts_with(fp, "freq ")) cur_freq = (u32)parse_dec(fp + 5);
                            const char *bp = line;
                            while (*bp && !starts_with(bp, "band ")) bp++;
                            if (starts_with(bp, "band ")) {
                                for (u32 bi = 0; bi < 11u; bi++)
                                    if (BAND_NAMES[bi][0] == bp[5]) cur_band = bi;
                            }
                            const char *cp = line;
                            while (*cp && !starts_with(cp, "ch ")) cp++;
                            if (starts_with(cp, "ch ")) cur_ch = (u32)parse_dec(cp + 3);

                            u32 nf = mhz_to_nf(cur_freq);
                            if (nf) {
                                u32 rb = 0;
                                u32 tres[2] = {0};
                                s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                s2_cmd(fd, CMD_SET_BW_EX, g_bw_code, BW_EX_MAGIC, 0, 0, &rsp, &rb, 4u, 3000);
                                cur_mode = 1;
                                mset(g_psd_peak, 0, sizeof(g_psd_peak));
                                reset_video();
                                resolve_ant();
                            }
                        } else if (starts_with(line, "set-mode digital")) {
                            cur_mode = 0;
                            reset_video();
                            g_search_hold = 0u;
                            g_gain_db = 0u;
                            g_slow_dc = 0u;
                            restore_digital_mode(fd);
                            render_canvas(0u, cur_freq, BAND_NAMES[cur_band], cur_ch, -110, (u32)g_ant_mode, 0u, ++frames, 0);
                        } else if (starts_with(line, "search ")) {
                            int do_all = starts_with(line + 7, "all");
                            u32 bb = cur_band, bc = cur_ch > 0 ? cur_ch - 1u : 0u;
                            run_live_scan(fd, do_all, &bb, &bc, &cur_dbm);
                            cur_band = bb; cur_ch = bc + 1u; cur_freq = BAND_FREQ[bb][bc];
                            u32 nf = mhz_to_nf(cur_freq);
                            if (nf) {
                                u32 tres[2] = {0};
                                s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                            }
                            reset_video();
                            render_canvas(cur_mode ? 1u : 2u, cur_freq, BAND_NAMES[cur_band], cur_ch,
                                          cur_dbm, (u32)g_ant_mode, hsync, ++frames, 0);
                        } else if (starts_with(line, "set-antenna ")) {
                            odji_ant_mode_t am = odji_ant_parse(line + 12);
                            if (am < ODJI_ANT_COUNT) {
                                g_ant_mode = am;
                                reset_video();
                                resolve_ant();
                                render_canvas(cur_mode ? 1u : 2u, cur_freq, BAND_NAMES[cur_band], cur_ch,
                                              cur_dbm, (u32)g_ant_mode, hsync, ++frames, 0);
                                write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                    (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "set-route ")) {
                            odji_route_t rr = odji_route_parse(line + 10);
                            if (rr < ODJI_ROUTE_COUNT) {
                                g_route = rr;
                                reset_video();
                                write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                    (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (streq(line, "set-latency low") || streq(line, "set-latency normal")) {
                            g_low_latency = streq(line, "set-latency low");
                        } else if (starts_with(line, "set-standard ")) {
                            /* Menu STANDARD row: 0 AUTO, 1 NTSC, 2 PAL. */
                            u32 v = (u32)parse_dec(line + 13);
                            g_std_sel = (v > 2u) ? 0u : v;
                            reset_video();
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "set-bw ")) {
                            u32 v = (u32)parse_dec(line + 7);
                            if (v == 3u || v == 4u || v == 5u) {
                                g_bw_code = v;
                                if (v != 4u) g_phase_decim = 0;   /* mutually exclusive */
                                reset_video();
                                u32 rb = 0;
                                s2_cmd(fd, CMD_SET_BW_EX, g_bw_code, BW_EX_MAGIC, 0, 0,
                                       &rsp, &rb, 4u, 3000);
                                write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                    (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "set-decim ")) {
                            g_phase_decim = parse_dec(line + 10) ? 1u : 0u;
                            if (g_phase_decim) g_bw_code = 4u;
                            reset_video();
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "set-window ")) {
                            /* Capture window in bytes (decimal or 0x). 0 restores
                             * the per-target default. The loop cost is dominated
                             * by arm/stop + USB round-trip, not by the fill, so a
                             * bigger window amortises the overhead. */
                            s32 v = parse_dec(line + 11);
                            g_iq_window = (v > 0) ? (u32)v : 0u;
                            reset_video();
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "set-hold ")) {
                            const char *a = line + 9;
                            while (*a == ' ') a++;
                            u32 en = (*a >= '0' && *a <= '9' && parse_dec(a) != 0u) ? 1u : 0u;
                            u32 hres[4] = {0};
                            if (s2_cmd(fd, CMD_SEARCH_HOLD, en, en ? 1u : 0u, 0u, 0u,
                                       &rsp, hres, sizeof(hres), 3000) == 0 && rsp.status == 0u) {
                                g_search_hold = en;
                            }
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "set-gain ")) {
                            const char *a = line + 9;
                            while (*a == ' ') a++;
                            if (*a >= '0' && *a <= '9') {
                                u32 gdb = parse_dec(a);
                                while (*a && *a != ' ') a++;
                                while (*a == ' ') a++;
                                u32 sdc = (*a >= '0' && *a <= '9' && parse_dec(a) != 0u) ? 1u : 0u;
                                u32 gres[4] = {0};
                                if (s2_cmd(fd, CMD_SET_GAIN, gdb, sdc, 0u, 0u,
                                           &rsp, gres, sizeof(gres), 3000) == 0 && rsp.status == 0u) {
                                    g_gain_db = gdb;
                                    g_slow_dc = sdc;
                                }
                                write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                    (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "center")) {
                            /* The goggles' LO and the VTX channel tables disagree
                             * by a few MHz (R2 read -57 dBm at 5690, -74 at the
                             * labelled 5695), which costs ~20 dB.  Fine-scan
                             * +-span MHz in 1 MHz steps and lock the best bin. */
                            u32 span = 6u;
                            const char *a = line + 6;
                            while (*a == ' ') a++;
                            if (*a >= '0' && *a <= '9') span = (u32)parse_dec(a);
                            if (span > 20u) span = 20u;
                            u32 best_f = cur_freq, best_rms = 0u;
                            for (s32 d = -(s32)span; d <= (s32)span; d++) {
                                s32 f = (s32)cur_freq + d;
                                if (f < 5000) continue;
                                u32 nf = mhz_to_nf((u32)f);
                                if (nf == 0u) continue;
                                u32 res[8] = {0};
                                if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0,
                                           &rsp, res, sizeof(res), 4000) != 0) continue;
                                if (rsp.status != 0u) continue;
                                u32 r2 = res[4] / 10u;
                                u32 r3 = res[6] / 10u;
                                u32 r = (r3 > r2) ? r3 : r2;
                                if (r > best_rms) { best_rms = r; best_f = (u32)f; }
                            }
                            if (best_rms > 0u && best_f != cur_freq) {
                                cur_freq = best_f;
                                u32 nf = mhz_to_nf(cur_freq);
                                if (nf != 0u) {
                                    u32 tres[2] = {0};
                                    s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres,
                                           sizeof(tres), 3000);
                                }
                                reset_video();
                            }
                            if (best_rms > 0u) cur_dbm = phase_rms_to_dbm(best_rms);
                            render_canvas(cur_mode ? 1u : 2u, cur_freq, BAND_NAMES[cur_band], cur_ch,
                                          cur_dbm, (u32)g_ant_mode, hsync, ++frames, 0);
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "ant-scan")) {
                            u32 aw = 0u, ar = 0u;
                            g_ant_auto_mask = ant_scan(fd, cur_freq, &aw, &ar);
                            g_ant_auto_word = aw;
                            resolve_ant();
                            reset_video();
                            cur_dbm = phase_rms_to_dbm(ar);
                            render_canvas(cur_mode ? 1u : 2u, cur_freq, BAND_NAMES[cur_band], cur_ch,
                                          cur_dbm, (u32)g_ant_mode, hsync, ++frames, 0);
                            write_analog_status(cur_dbm > -80 ? 1 : 0, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "ant-survey")) {
                            ant_survey(fd, cur_freq);
                            g_demod.seq_valid = 0;
                            cur_dbm = phase_rms_to_dbm(g_survey_best_rms);
                            write_analog_status(cur_dbm > -80 ? 1 : 0, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "gate-scan")) {
                            u32 n = 200u;
                            const char *a = line + 9;
                            while (*a == ' ') a++;
                            if (*a >= '0' && *a <= '9') n = (u32)parse_dec(a);
                            gate_scan_start(n);
                        } else if (starts_with(line, "slot-watch")) {
                            u32 n = 300u;
                            const char *a = line + 10;
                            while (*a == ' ') a++;
                            if (*a >= '0' && *a <= '9') n = (u32)parse_dec(a);
                            slot_watch_start(n);
                        } else if (starts_with(line, "capture")) {
                            if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, g_ant_mask, 0xffffu,
                                       &rsp, g_iq_buf, sizeof(g_iq_buf), 5000) == 0) {
                                save_iq_capture(cur_freq, g_iq_buf, rsp.len);
                            }
                        }
                        if (!saved) break;
                        line = nl + 1;
                        while (*line == '\n' || *line == '\r') line++;
                    }
                    cmd_pos += complete;
                }
            }
        }

        /* 3. If in ANALOG mode, run the selected route + antenna mode. */
        if (cur_mode == 1) {
            int ok = 0, cvbs_ok = 0;
            const u64 loop_start = now_us();
            odji_rx_tick(&g_rx, loop_start);
            auto_receive_tick(loop_start);
            const u32 fields_before = g_demod_inited ? g_demod.synced_fields : 0;
            struct video_view view = {cur_freq, cur_band, cur_ch, cur_dbm};
            static u32 stall_tick;
#ifdef ODJI_PROFILE
            const u64 prof_t0 = loop_start;
            g_prof_stream_canvas_us = 0;
#endif
            int ant_pair = odji_ant_is_pair(g_ant_mode) ? 1 : 0;
            int ant_div  = odji_ant_role_for(g_ant_mode) == ODJI_ANT_ROLE_DIV;
            int ant_comb = odji_ant_role_for(g_ant_mode) == ODJI_ANT_ROLE_COMBINE;
            if (g_route == ODJI_ROUTE_HOST_I16) {
                int force = ant_div ? -1 : 0;
                if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, analog_iq_bytes(), g_ant_mask, 0xffffu,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 3000) == 0) {
                    u32 wrap_off = 0u;
                    if (ant_comb) {
                        /* Phase-aligned combine needs a linear buffer. */
                        unroll_iq_buf(rsp.len, rsp.status);
                    } else {
                        wrap_off = iq_wrap_offset(rsp.status, rsp.len);
                    }
                    cur_dbm = process_iq_frame(g_iq_buf, rsp.len, ant_pair, force, ant_comb,
                                               wrap_off, &hsync, &cvbs_ok);
                    ok = 1;
                }
            } else if (g_route == ODJI_ROUTE_HOST_I16_RAW) {
                int force = ant_div ? -1 : 0;
                if (s2_cmd(fd, CMD_IQ_STREAM_RAW, analog_iq_bytes(), g_ant_mask, 0u, 1u,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 6000) == 0) {
                    cur_dbm = process_iq_frame(g_iq_buf, rsp.len, ant_pair, force,
                                               ant_comb, 0u, &hsync, &cvbs_ok);
                    ok = 1;
                }
            } else if (g_route == ODJI_ROUTE_HOST_I8) {
                int word = ant_div || ant_comb ? probe_pair(fd) : (int)g_ant_word;
                u32 ant_sel = (g_ant_mask & 0xffu) | ((word & 1u) << 8);
                if (word >= 0 && s2_cmd(fd, CMD_IQ_STREAM_I8, ant_sel, 2u, analog_iq_bytes(), 0u,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 6000) == 0) {
                    cur_dbm = process_i8_frame(g_iq_buf, rsp.len, &hsync, &cvbs_ok);
                    ok = 1;
                }
            } else if (g_route == ODJI_ROUTE_AP_S8) {
                int word = ant_div || ant_comb ? probe_pair(fd) : (int)g_ant_word;
                ok = word >= 0 && receive_phase(fd, (u32)word, &rsp, &view, &hsync, &cvbs_ok) == 0;
                if (ok) cur_dbm = view.db;
            } else { /* ODJI_ROUTE_RAW: capture only, no live demod */
                if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, g_ant_mask, 0xffffu,
                           &rsp, g_iq_buf, sizeof(g_iq_buf), 5000) == 0) {
                    save_iq_capture(cur_freq, g_iq_buf, rsp.len);
                    u32 r0 = chain_rms_x10(g_iq_buf, rsp.len, 0u);
                    u32 r1 = chain_rms_x10(g_iq_buf, rsp.len, 1u);
                    cur_dbm = phase_rms_to_dbm(ant_pair && r1 > r0 ? r1 : r0);
                    hsync = 0;
                    cvbs_ok = 0;
                    ok = 1;
                }
            }
#ifdef ODJI_PROFILE
            const u64 prof_t1 = now_us();
            const u64 prof_bytes = ok ? (u64)rsp.len : 0u;
#endif
            if (ok) {
                /* Count capture loop iterations separately from synced
                 * fields and successful video canvas writes. */
                if (cur_dbm > -75 || cvbs_ok || g_rx.last_canvas_us) frames++;
                view.db = cur_dbm;
                if (g_demod_inited && !(g_low_latency && g_route == ODJI_ROUTE_AP_S8))
                    publish_fields(&view, g_demod.synced_fields - fields_before);
                u64 tnow = now_us();
                if (!g_rx.last_canvas_us && (cur_dbm > -75 || cvbs_ok) &&
                    tnow - g_canvas_last_us >= CANVAS_MIN_INTERVAL_US) {
                    g_canvas_last_us = tnow;
                    render_canvas(1u, cur_freq, BAND_NAMES[cur_band], cur_ch, cur_dbm,
                                  (u32)g_ant_mode, hsync, frames, 0);
                }
            } else {
                /* A missing or incomplete transfer is a discontinuity. */
                g_demod_inited = 0;
                g_rx.votes = 0;
                g_rx_lane = g_quality0 = g_quality1 = -1;
                cur_dbm = -110;
                hsync = 0;
                cvbs_ok = 0;
                /* Reopen USB handle cleanly if Sparrow2 re-enumerated */
                close_sparrow2_bulk10(fd);
                sleep_ms(250);
                fd = open_sparrow2_bulk10();
            }
            g_last_hsync = hsync;
            g_last_cvbs = (u32)cvbs_ok;
            /* Stall watchdog: a register read every 16 windows (~0.5 s) is cheap and
             * catches the wedge before the canvas just freezes. */
            if (ok && g_gate_left > 0u) gate_scan_tick(fd);
            if (ok && g_slot_left > 0u) slot_watch_tick(fd);
            if (ok && (++stall_tick & 15u) == 0u && stall_check(fd) && !g_stall) {
                g_demod_inited = 0;
                /* One in-daemon attempt before flagging: restore the stock scan,
                 * re-tune and re-read the pointer.  A wedged dump engine usually
                 * survives this, so the flag still matters. */
                u32 rb = 0u;
                g_search_hold = 0u;
                g_gain_db = 0u;
                g_slow_dc = 0u;
                s2_cmd(fd, CMD_RESTORE_DIGITAL, 0, 0, 0, 0, &rsp, &rb, 4u, 3000);
                sleep_ms(300);
                u32 nf_r = mhz_to_nf(cur_freq);
                if (nf_r) {
                    u32 tres[2] = {0};
                    s2_cmd(fd, CMD_TUNE_5G, nf_r, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                }
                /* RESTORE_DIGITAL leaves the stock 20 MHz slot; re-apply the
                 * 10 MHz analog bandwidth or the next window is half-length. */
                {
                    u32 bw = 0u;
                    s2_cmd(fd, CMD_SET_BW_EX, 4u, BW_EX_MAGIC, 0, 0, &rsp, &bw, 4u, 3000);
                }
                sleep_ms(300);
                u32 p2 = 1u;
                if (s2_r32(fd, 0x5002005cu, &p2) == 0 && p2 != 0u) {
                    g_stall_hits = 0u;
                } else {
                    g_stall = 1u;
                    odji_write_atomic("stall.tmp", "stall.flag", "stall\n", 6u);
                    write_analog_status(0, -110, 0u, 0u);
                }
            }
            /* Time-based reporting also covers quiet channels and slow reads. */
            u64 status_us = now_us();
            if (status_us - last_status_us >= 100000u) {
                write_analog_status(ok && cur_dbm > -80, cur_dbm, frames,
                                    (u32)((status_us - t_start) / 1000000ULL));
                last_status_us = status_us;
            }
#ifdef ODJI_PROFILE
            {
                const u64 prof_t2 = now_us();
                prof_tick(prof_t1 - prof_t0 - g_prof_stream_canvas_us,
                          prof_t2 - prof_t1 + g_prof_stream_canvas_us, prof_bytes);
            }
#endif
            /* Keep the analog video stream moving: the USB transfer and demod
             * already pace the loop, so a long sleep here only lowers the field
             * rate.  Fall back to the relaxed 30 ms when no video is held. */
            if (ok && g_low_latency && g_route == ODJI_ROUTE_AP_S8)
                sleep_ms(1);
            else
                sleep_ms(g_rx.last_canvas_us ? 5 : 30);
        } else {
            /* Digital mode: lightweight idle poll + periodic status heartbeat */
            static u32 idle_ticks;
            if ((++idle_ticks % 20u) == 0u) {
                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
            }
            sleep_ms(50);
        }
    }
}

#ifndef ODJI_RX_HOST_TEST
__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "ldr x0, [sp]\n"
        "add x1, sp, #8\n"
        "bl c_main\n"
        "mov x8, #94\n"
        "svc #0\n"
    );
}
#endif
