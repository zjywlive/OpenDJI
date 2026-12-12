/*
 * analog_routes.c — freestanding antenna/route helpers (no libc).
 */
#include "analog_routes.h"

static char ar_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ar_ieq(const char *a, const char *b)
{
    while (*a && ar_lower(*a) == ar_lower(*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

static int ar_atoi(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static int ar_hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a hex number, with or without a leading 0x.  Returns -1 on bad input. */
static int ar_hex(const char *s)
{
    int v = 0, digits = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        int h = ar_hexval(*s);
        if (h < 0) break;
        v = (v << 4) | h;
        digits++;
        if (digits > 8) return -1;
        s++;
    }
    return digits ? v : -1;
}

/* Match a case-insensitive prefix and return the remainder. */
static const char *ar_prefix(const char *s, const char *p)
{
    while (*p) {
        if (ar_lower(*s) != ar_lower(*p)) return 0;
        s++; p++;
    }
    return s;
}

static const odji_ant_desc_t ANT_DESC[ODJI_ANT_COUNT] = {
    { 0x0cu, 0u, 0u,    "auto",     "AUTO",     ODJI_ANT_ROLE_SINGLE },
    { 0x04u, 0u, 0u,    "ant2",     "ANT2",     ODJI_ANT_ROLE_SINGLE },
    { 0x08u, 0u, 0u,    "ant3",     "ANT3",     ODJI_ANT_ROLE_SINGLE },
    { 0x01u, 0u, 0u,    "rx0",      "RX0",      ODJI_ANT_ROLE_SINGLE },
    { 0x02u, 0u, 0u,    "rx1",      "RX1",      ODJI_ANT_ROLE_SINGLE },
    { 0x0cu, 0u, 0x0cu, "mimo",     "MIMO",     ODJI_ANT_ROLE_MIMO },
    { 0x0cu, 0u, 0x0cu, "div",      "DIV",      ODJI_ANT_ROLE_DIV },
    { 0x03u, 0u, 0x03u, "mimo01",   "MIMO01",   ODJI_ANT_ROLE_MIMO },
    { 0x0cu, 0u, 0x0cu, "combine",  "COMBINE",  ODJI_ANT_ROLE_COMBINE },
    { 0x03u, 0u, 0x03u, "div01",    "DIV01",    ODJI_ANT_ROLE_DIV },
    { 0x03u, 0u, 0x03u, "combine01","COMBINE01",ODJI_ANT_ROLE_COMBINE },
    { 0x05u, 0u, 0x05u, "mimo02",   "MIMO02",   ODJI_ANT_ROLE_MIMO },
    { 0x05u, 0u, 0x05u, "div02",    "DIV02",    ODJI_ANT_ROLE_DIV },
    { 0x05u, 0u, 0x05u, "combine02","COMBINE02",ODJI_ANT_ROLE_COMBINE },
    { 0x09u, 0u, 0x09u, "mimo03",   "MIMO03",   ODJI_ANT_ROLE_MIMO },
    { 0x09u, 0u, 0x09u, "div03",    "DIV03",    ODJI_ANT_ROLE_DIV },
    { 0x09u, 0u, 0x09u, "combine03","COMBINE03",ODJI_ANT_ROLE_COMBINE },
    { 0x06u, 0u, 0x06u, "mimo12",   "MIMO12",   ODJI_ANT_ROLE_MIMO },
    { 0x06u, 0u, 0x06u, "div12",    "DIV12",    ODJI_ANT_ROLE_DIV },
    { 0x06u, 0u, 0x06u, "combine12","COMBINE12",ODJI_ANT_ROLE_COMBINE },
    { 0x0au, 0u, 0x0au, "mimo13",   "MIMO13",   ODJI_ANT_ROLE_MIMO },
    { 0x0au, 0u, 0x0au, "div13",    "DIV13",    ODJI_ANT_ROLE_DIV },
    { 0x0au, 0u, 0x0au, "combine13","COMBINE13",ODJI_ANT_ROLE_COMBINE },
    { 0x0cu, 0u, 0x0cu, "mrc",      "MRC",      ODJI_ANT_ROLE_COMBINE },
};

odji_ant_mode_t odji_ant_mode_from_mask(uint32_t mask, odji_ant_role_t role)
{
    if (!odji_ant_mask_valid(mask)) return ODJI_ANT_COUNT;
    int bits = odji_ant_mask_bits(mask);
    if (bits == 1) {
        for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
            if (ANT_DESC[i].role == ODJI_ANT_ROLE_SINGLE && ANT_DESC[i].mask == mask)
                return (odji_ant_mode_t)i;
        }
        return ODJI_ANT_COUNT;
    }
    if (role == ODJI_ANT_ROLE_SINGLE) role = ODJI_ANT_ROLE_MIMO;
    for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
        if (ANT_DESC[i].mask == mask && ANT_DESC[i].role == (uint32_t)role)
            return (odji_ant_mode_t)i;
    }
    return ODJI_ANT_COUNT;
}

odji_ant_mode_t odji_ant_parse(const char *s)
{
    if (!s) return ODJI_ANT_COUNT;
    while (*s == ' ' || *s == '\t') s++;

    /* Raw-mask forms: 0xNN, mask:0xNN, div:0xNN, combine:0xNN, mimo:0xNN. */
    const char *rest = 0;
    odji_ant_role_t role = ODJI_ANT_ROLE_MIMO;
    if ((rest = ar_prefix(s, "mask:")) != 0 || (rest = ar_prefix(s, "m:")) != 0) {
        role = ODJI_ANT_ROLE_MIMO;
        s = rest;
    } else if ((rest = ar_prefix(s, "div:")) != 0) {
        role = ODJI_ANT_ROLE_DIV;
        s = rest;
    } else if ((rest = ar_prefix(s, "combine:")) != 0) {
        role = ODJI_ANT_ROLE_COMBINE;
        s = rest;
    } else if ((rest = ar_prefix(s, "mimo:")) != 0) {
        role = ODJI_ANT_ROLE_MIMO;
        s = rest;
    } else if ((rest = ar_prefix(s, "pair:")) != 0) {
        role = ODJI_ANT_ROLE_MIMO;
        s = rest;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        int v = ar_hex(s);
        if (v < 0) return ODJI_ANT_COUNT;
        return odji_ant_mode_from_mask((uint32_t)v, role);
    }

    if (*s >= '0' && *s <= '9') {
        int v = ar_atoi(s);
        return (v >= 0 && v < (int)ODJI_ANT_COUNT) ? (odji_ant_mode_t)v : ODJI_ANT_COUNT;
    }
    for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
        if (ar_ieq(s, ANT_DESC[i].name)) return (odji_ant_mode_t)i;
    }

    /* Common aliases. */
    if (ar_ieq(s, "a") || ar_ieq(s, "chain0") || ar_ieq(s, "ant0")) return ODJI_ANT_ANT2;
    if (ar_ieq(s, "b") || ar_ieq(s, "chain1") || ar_ieq(s, "ant1")) return ODJI_ANT_ANT3;
    if (ar_ieq(s, "diversity") || ar_ieq(s, "sel")) return ODJI_ANT_DIV;
    if (ar_ieq(s, "both") || ar_ieq(s, "2x2") || ar_ieq(s, "pair")) return ODJI_ANT_MIMO;
    if (ar_ieq(s, "mimo23")) return ODJI_ANT_MIMO;
    if (ar_ieq(s, "div23")) return ODJI_ANT_DIV;
    if (ar_ieq(s, "combine23")) return ODJI_ANT_COMBINE;

    /* pair01..pair13 -> the matching MIMO pair. */
    rest = ar_prefix(s, "pair");
    if (rest && *rest) {
        for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
            if (ANT_DESC[i].role == ODJI_ANT_ROLE_MIMO &&
                ar_ieq(rest, ANT_DESC[i].label + 4)) /* skip "MIMO" */
                return (odji_ant_mode_t)i;
        }
    }
    return ODJI_ANT_COUNT;
}

const char *odji_ant_name(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].name : "?";
}

const char *odji_ant_label(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].label : "?";
}

const char *odji_ant_role_name(odji_ant_role_t role)
{
    switch (role) {
    case ODJI_ANT_ROLE_SINGLE:  return "single";
    case ODJI_ANT_ROLE_MIMO:    return "mimo";
    case ODJI_ANT_ROLE_DIV:     return "div";
    case ODJI_ANT_ROLE_COMBINE: return "combine";
    default:                    return "?";
    }
}

odji_ant_role_t odji_ant_role_for(odji_ant_mode_t mode)
{
    if (mode >= ODJI_ANT_COUNT) return ODJI_ANT_ROLE_SINGLE;
    return (odji_ant_role_t)ANT_DESC[mode].role;
}

odji_route_t odji_route_parse(const char *s)
{
    if (!s) return ODJI_ROUTE_COUNT;
    while (*s == ' ' || *s == '\t') s++;
    if (*s >= '0' && *s <= '9') {
        int v = ar_atoi(s);
        return (v >= 0 && v < (int)ODJI_ROUTE_COUNT) ? (odji_route_t)v : ODJI_ROUTE_COUNT;
    }
    if (ar_ieq(s, "host16") || ar_ieq(s, "i16") || ar_ieq(s, "host")) return ODJI_ROUTE_HOST_I16;
    if (ar_ieq(s, "host16raw") || ar_ieq(s, "i16raw") || ar_ieq(s, "raw16")) return ODJI_ROUTE_HOST_I16_RAW;
    if (ar_ieq(s, "host8")  || ar_ieq(s, "i8"))  return ODJI_ROUTE_HOST_I8;
    if (ar_ieq(s, "ap8")    || ar_ieq(s, "fm8") || ar_ieq(s, "s8")) return ODJI_ROUTE_AP_S8;
    if (ar_ieq(s, "raw")    || ar_ieq(s, "file")) return ODJI_ROUTE_RAW;
    return ODJI_ROUTE_COUNT;
}

const char *odji_route_name(odji_route_t route)
{
    switch (route) {
    case ODJI_ROUTE_HOST_I16: return "host16";
    case ODJI_ROUTE_HOST_I8:  return "host8";
    case ODJI_ROUTE_AP_S8:    return "ap8";
    case ODJI_ROUTE_RAW:      return "raw";
    case ODJI_ROUTE_HOST_I16_RAW: return "host16raw";
    default:                  return "?";
    }
}

const char *odji_route_label(odji_route_t route)
{
    switch (route) {
    case ODJI_ROUTE_HOST_I16: return "HOST16";
    case ODJI_ROUTE_HOST_I8:  return "HOST8";
    case ODJI_ROUTE_AP_S8:    return "AP8";
    case ODJI_ROUTE_RAW:      return "RAW";
    case ODJI_ROUTE_HOST_I16_RAW: return "HOST16R";
    default:                  return "?";
    }
}

const odji_ant_desc_t *odji_ant_desc(odji_ant_mode_t mode, int g3)
{
    if (mode >= ODJI_ANT_COUNT) mode = ODJI_ANT_AUTO;
    if (!g3 && (ANT_DESC[mode].mask & ~0x0cu)) return &ANT_DESC[ODJI_ANT_AUTO];
    return &ANT_DESC[mode];
}

uint32_t odji_ant_mask_for(odji_ant_mode_t mode, int g3)
{
    return odji_ant_desc(mode, g3)->mask;
}

uint32_t odji_ant_word_for(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].word : 0u;
}

int odji_ant_scan_masks(int g3, uint32_t *masks, int max_masks)
{
    static const uint32_t n3_masks[] = { 0x04u, 0x08u };
    static const uint32_t g3_masks[] = { 0x01u, 0x02u, 0x04u, 0x08u };
    const uint32_t *src = g3 ? g3_masks : n3_masks;
    int n = g3 ? 4 : 2;
    if (n > max_masks) n = max_masks;
    for (int i = 0; i < n; i++) masks[i] = src[i];
    return n;
}

int odji_ant_scan_is_23(const uint32_t *masks, int n)
{
    if (!masks || n <= 0) return 0;
    for (int i = 0; i < n; i++)
        if (masks[i] != 0x04u && masks[i] != 0x08u) return 0;
    return 1;
}

int odji_ant_pair_masks(int g3, uint32_t *masks, int max_masks)
{
    static const uint32_t n3_pairs[] = { 0x0cu };
    static const uint32_t g3_pairs[] = { 0x03u, 0x05u, 0x09u, 0x06u, 0x0au, 0x0cu };
    const uint32_t *src = g3 ? g3_pairs : n3_pairs;
    int n = g3 ? 6 : 1;
    if (n > max_masks) n = max_masks;
    for (int i = 0; i < n; i++) masks[i] = src[i];
    return n;
}

int odji_ant_mask_bits(uint32_t mask)
{
    int n = 0;
    mask &= 0x0fu;
    while (mask) { n += (int)(mask & 1u); mask >>= 1; }
    return n;
}

int odji_ant_mask_valid(uint32_t mask)
{
    if (mask & ~0x0fu) return 0;
    int bits = odji_ant_mask_bits(mask);
    return bits == 1 || bits == 2;
}

uint32_t odji_ant_pair_low(uint32_t mask)
{
    mask &= 0x0fu;
    return mask & (~mask + 1u); /* lowest set bit */
}

uint32_t odji_ant_pair_high(uint32_t mask)
{
    mask &= 0x0fu;
    return mask & (mask - 1u); /* clear lowest set bit */
}

int odji_ant_is_pair(odji_ant_mode_t mode)
{
    if (mode >= ODJI_ANT_COUNT) return 0;
    return ANT_DESC[mode].pair_mask != 0u;
}

int odji_pair_stats(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1,
                    int64_t *out_dot, int *out_sign)
{
    if (out_pow0) *out_pow0 = 0u;
    if (out_pow1) *out_pow1 = 0u;
    if (out_dot) *out_dot = 0;
    if (out_sign) *out_sign = 1;
    if (!iq || npairs == 0u) return -1;

    /* Measure the last quarter: ring priming and stale single-lane data live
     * near the start, while the tail is the most recently captured block. */
    uint32_t n = npairs / 4u;
    uint32_t start = npairs - n;
    if (n == 0u) return -1;
    if (n > 65536u) n = 65536u;
    int64_t s0i = 0, s0q = 0, s1i = 0, s1q = 0;
    for (uint32_t k = start; k < start + n; k++) {
        s0i += iq[4u * k + 0u]; s0q += iq[4u * k + 1u];
        s1i += iq[4u * k + 2u]; s1q += iq[4u * k + 3u];
    }
    int32_t m0i = (int32_t)(s0i / (int64_t)n), m0q = (int32_t)(s0q / (int64_t)n);
    int32_t m1i = (int32_t)(s1i / (int64_t)n), m1q = (int32_t)(s1q / (int64_t)n);

    uint64_t e0 = 0, e1 = 0;
    int64_t dot = 0;
    for (uint32_t k = start; k < start + n; k++) {
        int32_t di0 = (int32_t)iq[4u * k + 0u] - m0i;
        int32_t dq0 = (int32_t)iq[4u * k + 1u] - m0q;
        int32_t di1 = (int32_t)iq[4u * k + 2u] - m1i;
        int32_t dq1 = (int32_t)iq[4u * k + 3u] - m1q;
        e0 += (uint64_t)(di0 * di0 + dq0 * dq0);
        e1 += (uint64_t)(di1 * di1 + dq1 * dq1);
        dot += (int64_t)di0 * di1 + (int64_t)dq0 * dq1;
    }
    if (out_pow0) *out_pow0 = e0;
    if (out_pow1) *out_pow1 = e1;
    if (out_dot) *out_dot = dot;
    if (out_sign) *out_sign = dot < 0 ? -1 : 1;
    return 0;
}

int odji_combine_sign(const int16_t *iq, uint32_t npairs, int32_t *out_dot)
{
    if (out_dot) *out_dot = 0;
    if (!iq || npairs == 0u) return 1;

    uint32_t n = npairs / 4u;
    uint32_t start = npairs - n;
    if (n == 0u) return 1;
    if (n > 8192u) n = 8192u;
    int64_t s0i = 0, s0q = 0, s1i = 0, s1q = 0;
    for (uint32_t k = start; k < start + n; k++) {
        s0i += iq[4u * k + 0u]; s0q += iq[4u * k + 1u];
        s1i += iq[4u * k + 2u]; s1q += iq[4u * k + 3u];
    }
    int32_t m0i = (int32_t)(s0i / (int64_t)n), m0q = (int32_t)(s0q / (int64_t)n);
    int32_t m1i = (int32_t)(s1i / (int64_t)n), m1q = (int32_t)(s1q / (int64_t)n);

    int64_t dot = 0;
    for (uint32_t k = start; k < start + n; k++) {
        int32_t di0 = (int32_t)iq[4u * k + 0u] - m0i;
        int32_t dq0 = (int32_t)iq[4u * k + 1u] - m0q;
        int32_t di1 = (int32_t)iq[4u * k + 2u] - m1i;
        int32_t dq1 = (int32_t)iq[4u * k + 3u] - m1q;
        dot += (int64_t)di0 * di1 + (int64_t)dq0 * dq1;
    }
    if (out_dot) {
        if (dot > 0x7fffffffLL) *out_dot = 0x7fffffff;
        else if (dot < -0x80000000LL) *out_dot = -0x80000000;
        else *out_dot = (int32_t)dot;
    }
    return dot < 0 ? -1 : 1;
}

void odji_combine_i16(const int16_t *iq, uint32_t npairs, int sign, int16_t *out_iq)
{
    if (!iq || !out_iq) return;
    for (uint32_t k = 0; k < npairs; k++) {
        int32_t i = ((int32_t)iq[4u * k + 0u] + (int32_t)sign * (int32_t)iq[4u * k + 2u]) / 2;
        int32_t q = ((int32_t)iq[4u * k + 1u] + (int32_t)sign * (int32_t)iq[4u * k + 3u]) / 2;
        if (i >  32767) i =  32767; else if (i < -32768) i = -32768;
        if (q >  32767) q =  32767; else if (q < -32768) q = -32768;
        out_iq[2u * k + 0u] = (int16_t)i;
        out_iq[2u * k + 1u] = (int16_t)q;
    }
}

int odji_div_choose(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1)
{
    if (out_pow0) *out_pow0 = 0u;
    if (out_pow1) *out_pow1 = 0u;
    if (!iq || npairs == 0u) return 0;

    uint32_t n = npairs / 4u;
    uint32_t start = npairs - n;
    if (n == 0u) return 0;
    int64_t s0i = 0, s0q = 0, s1i = 0, s1q = 0;
    for (uint32_t k = start; k < start + n; k++) {
        s0i += iq[4u * k + 0u];
        s0q += iq[4u * k + 1u];
        s1i += iq[4u * k + 2u];
        s1q += iq[4u * k + 3u];
    }
    int32_t m0i = (int32_t)(s0i / (int64_t)n);
    int32_t m0q = (int32_t)(s0q / (int64_t)n);
    int32_t m1i = (int32_t)(s1i / (int64_t)n);
    int32_t m1q = (int32_t)(s1q / (int64_t)n);

    uint64_t e0 = 0, e1 = 0;
    for (uint32_t k = start; k < start + n; k++) {
        int32_t di0 = (int32_t)iq[4u * k + 0u] - m0i;
        int32_t dq0 = (int32_t)iq[4u * k + 1u] - m0q;
        int32_t di1 = (int32_t)iq[4u * k + 2u] - m1i;
        int32_t dq1 = (int32_t)iq[4u * k + 3u] - m1q;
        e0 += (uint64_t)(di0 * di0 + dq0 * dq0);
        e1 += (uint64_t)(di1 * di1 + dq1 * dq1);
    }
    if (out_pow0) *out_pow0 = e0;
    if (out_pow1) *out_pow1 = e1;
    return (e1 > e0) ? 1 : 0;
}

static int16_t clip_sample(float x)
{
    return x > 32767 ? 32767 : x < -32768 ? -32768 : (int16_t)x;
}

/* Estimate the relative complex channel from a common window. With equal
 * noise on both receivers, conjugate channel weights approximate MRC. Use
 * the stronger lane as reference so a silent lane contributes zero. */
void odji_mrc_i16(const int16_t *iq, uint32_t npairs, int16_t *out)
{
    if (!iq || !out || !npairs) return;
    uint32_t n = npairs > 8192u ? 8192u : npairs;
    int32_t dc[4] = {0};
    for (uint32_t k = 0; k < n; k++)
        for (int j = 0; j < 4; j++) dc[j] += iq[4u*k + j];
    for (int j = 0; j < 4; j++) dc[j] /= (int32_t)n;
    int64_t power0 = 0, power1 = 0, re = 0, im = 0;
    for (uint32_t k = 0; k < n; k++) {
        int64_t i = iq[4u*k] - dc[0], q = iq[4u*k+1] - dc[1];
        int64_t u = iq[4u*k+2] - dc[2], v = iq[4u*k+3] - dc[3];
        power0 += i*i + q*q;
        power1 += u*u + v*v;
        re += i*u + q*v;
        im += q*u - i*v;
    }
    unsigned a = power0 >= power1 ? 0 : 2, b = 2 - a;
    float power = (float)(a ? power1 : power0);
    float x = power ? (float)re / power : 0;
    float y = power ? (float)(a ? -im : im) / power : 0;
    float scale = 1.0f / (1.0f + x*x + y*y);
    for (uint32_t k = 0; k < npairs; k++, iq += 4) {
        float i = iq[a] - dc[a], q = iq[a+1] - dc[a+1];
        float u = iq[b] - dc[b], v = iq[b+1] - dc[b+1];
        out[2u*k]   = clip_sample((i + x*u - y*v) * scale);
        out[2u*k+1] = clip_sample((q + y*u + x*v) * scale);
    }
}
