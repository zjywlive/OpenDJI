/* Host test for analog_routes.c — every antenna mode, pair, route and selector. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "analog_routes.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

/* A constant-envelope FM-like lane with alternating phase slopes and a
 * second, stronger, uncorrelated noise lane. No libm or capture required. */
static void check_diversity(void)
{
    enum { N = 16384 };
    static int16_t pair[4*N], out[2*N];
    static const int16_t sine[] = {0, 212, 300, 212, 0, -212, -300, -212};
    uint32_t rng = 0x3176abcd;
    for (int video = 0; video < 2; video++) {
        int phase = 0;
        for (int k = 0; k < N; k++) {
            phase = (phase + ((k % 983 < 72) ? 6 : (k / 64 & 1) ? 1 : 7)) & 7;
            pair[4*k+2*video] = sine[phase];
            pair[4*k+2*video+1] = sine[(phase+2)&7];
            for (int j = 0; j < 2; j++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                pair[4*k+2*(1-video)+j] = (int16_t)((int)(rng & 2047u) - 1024);
            }
        }
        int good = odji_iq_quality(pair, N, video);
        int noise = odji_iq_quality(pair, N, 1-video);
        CHECK(good > noise + 40 && good <= 100 && noise >= 0, "FM quality separates noise");
        uint64_t powers[2];
        CHECK(odji_div_choose(pair, N, &powers[0], &powers[1]) == video,
              "DIV prefers coherent video over stronger noise");
        CHECK(powers[1-video] > 4u * powers[video], "noise really is stronger");
        odji_mrc_i16(pair, N, out);
        int worst = 0;
        for (int k = 0; k < N; k++) {
            int error = out[2*k] - pair[4*k+2*video];
            if (error < 0) error = -error;
            if (error > worst) worst = error;
        }
        CHECK(worst < 20, "MRC does not add the interfering lane");
        CHECK(odji_mrc_i16_selected(pair, N, -1, pair) == video, "automatic single-lane result");
        CHECK(memcmp(out, pair, sizeof out) == 0, "in-place fallback");
    }

    for (int k = 0; k < N; k++) {
        pair[4*k] = (k&1) ? 1000 : -1000;
        pair[4*k+1] = (k&2) ? 1000 : -1000;
        pair[4*k+2] = -pair[4*k+1];
        pair[4*k+3] = pair[4*k];
    }
    CHECK(odji_mrc_i16_selected(pair, N, 1, out) == 2, "coherent quadrature still combines");
    CHECK(out[0] == -1000 && out[1] == -1000, "no aliasing on long periodic input");
    for (int k = N/2; k < N; k++) {
        pair[4*k+2] *= -1;
        pair[4*k+3] *= -1;
    }
    CHECK(odji_mrc_i16_selected(pair, N, 1, out) == 1, "phase flip honors fallback");
    CHECK(out[0] == 1000 && out[N] == -1000, "phase flip never cancels half the output");
    for (int k = 0; k < N; k++) {
        pair[4*k+2] = pair[4*k] / 10;
        pair[4*k+3] = pair[4*k+1] / 10;
    }
    CHECK(odji_mrc_i16_selected(pair, N, -1, out) == 0, "extreme power imbalance");
    CHECK(odji_iq_quality(pair, 255, 0) == -1 && odji_iq_quality(pair, N, 2) == -1,
          "quality rejects short windows or invalid lane");
    CHECK(odji_mrc_i16_selected(pair, N, 2, out) == -1, "reject invalid preference");
    memset(pair, 0, sizeof pair);
    CHECK(odji_iq_quality(pair, N, 1) == 0, "silent lane");
    for (int k = 0; k < N; k++) {
        pair[4*k] = pair[4*k+1] = k == N-1 ? INT16_MIN : INT16_MAX;
    }
    CHECK(odji_div_choose(pair, N, 0, 0) == 0, "full-scale DC-removed power");
    CHECK(odji_mrc_i16_selected(pair, N, 1, out) == 0, "silent preferred lane");
}

int main(void)
{
    CHECK(odji_ant_parse("auto") == ODJI_ANT_AUTO, "parse auto");
    CHECK(odji_ant_parse("ANT2") == ODJI_ANT_ANT2, "parse ANT2 case-insensitive");
    CHECK(odji_ant_parse("ant2") == ODJI_ANT_ANT2, "parse ant2");
    CHECK(odji_ant_parse("ant3") == ODJI_ANT_ANT3, "parse ant3");
    CHECK(odji_ant_parse("rx0")  == ODJI_ANT_RX0,  "parse rx0");
    CHECK(odji_ant_parse("rx1")  == ODJI_ANT_RX1,  "parse rx1");
    CHECK(odji_ant_parse("mimo") == ODJI_ANT_MIMO, "parse mimo");
    CHECK(odji_ant_parse("mimo01") == ODJI_ANT_MIMO01, "parse mimo01");
    CHECK(odji_ant_parse("combine") == ODJI_ANT_COMBINE, "parse combine");
    CHECK(odji_ant_parse("div")  == ODJI_ANT_DIV,  "parse div");
    CHECK(odji_ant_parse("6")    == ODJI_ANT_DIV,  "parse numeric");
    CHECK(odji_ant_parse("bogus") == ODJI_ANT_COUNT, "reject bogus");

    CHECK(odji_ant_parse("2x2") == ODJI_ANT_MIMO, "2x2 is the MIMO alias, not antenna 2");
    CHECK(odji_ant_parse("6oops") == ODJI_ANT_COUNT, "reject junk after antenna");
    CHECK(odji_ant_parse("0x04oops") == ODJI_ANT_COUNT, "reject junk after raw mask");
    CHECK(odji_ant_parse("0x100000004") == ODJI_ANT_COUNT, "reject overflowing mask");
    CHECK(odji_route_parse("0x") == ODJI_ROUTE_COUNT, "reject junk after route");
    CHECK(odji_route_parse("4294967296") == ODJI_ROUTE_COUNT, "reject overflowing route");
    /* Every canonical name round-trips, and every pair has all three roles. */
    for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
        const char *n = odji_ant_name((odji_ant_mode_t)i);
        CHECK(n && *n, "mode has a name");
        CHECK(odji_ant_parse(n) == (odji_ant_mode_t)i, "mode name round-trip");
    }
    CHECK(odji_ant_parse("div01") == ODJI_ANT_DIV01, "parse div01");
    CHECK(odji_ant_parse("combine01") == ODJI_ANT_COMBINE01, "parse combine01");
    CHECK(odji_ant_parse("mimo02") == ODJI_ANT_MIMO02, "parse mimo02");
    CHECK(odji_ant_parse("div02") == ODJI_ANT_DIV02, "parse div02");
    CHECK(odji_ant_parse("combine02") == ODJI_ANT_COMBINE02, "parse combine02");
    CHECK(odji_ant_parse("mimo03") == ODJI_ANT_MIMO03, "parse mimo03");
    CHECK(odji_ant_parse("div03") == ODJI_ANT_DIV03, "parse div03");
    CHECK(odji_ant_parse("combine03") == ODJI_ANT_COMBINE03, "parse combine03");
    CHECK(odji_ant_parse("mimo12") == ODJI_ANT_MIMO12, "parse mimo12");
    CHECK(odji_ant_parse("div12") == ODJI_ANT_DIV12, "parse div12");
    CHECK(odji_ant_parse("combine12") == ODJI_ANT_COMBINE12, "parse combine12");
    CHECK(odji_ant_parse("mimo13") == ODJI_ANT_MIMO13, "parse mimo13");
    CHECK(odji_ant_parse("div13") == ODJI_ANT_DIV13, "parse div13");
    CHECK(odji_ant_parse("combine13") == ODJI_ANT_COMBINE13, "parse combine13");
    CHECK(odji_ant_parse("mimo23") == ODJI_ANT_MIMO, "alias mimo23");
    CHECK(odji_ant_parse("pair01") == ODJI_ANT_MIMO01, "alias pair01");
    CHECK(odji_ant_parse("pair13") == ODJI_ANT_MIMO13, "alias pair13");

    /* Raw mask syntax: bare 0xNN, mask:, div: and combine:. */
    CHECK(odji_ant_parse("0x03") == ODJI_ANT_MIMO01, "raw mask 0x03 -> mimo01");
    CHECK(odji_ant_parse("0x04") == ODJI_ANT_ANT2, "raw mask 0x04 -> ant2");
    CHECK(odji_ant_parse("0x05") == ODJI_ANT_MIMO02, "raw mask 0x05 -> mimo02");
    CHECK(odji_ant_parse("mask:0x06") == ODJI_ANT_MIMO12, "mask:0x06 -> mimo12");
    CHECK(odji_ant_parse("div:0x05") == ODJI_ANT_DIV02, "div:0x05 -> div02");
    CHECK(odji_ant_parse("combine:0x0a") == ODJI_ANT_COMBINE13, "combine:0x0a -> combine13");
    CHECK(odji_ant_parse("mimo:0x0c") == ODJI_ANT_MIMO, "mimo:0x0c -> mimo");
    CHECK(odji_ant_parse("0x00") == ODJI_ANT_COUNT, "reject empty mask");
    CHECK(odji_ant_parse("0x0f") == ODJI_ANT_COUNT, "reject 4-chain mask");
    CHECK(odji_ant_parse("0x07") == ODJI_ANT_COUNT, "reject 3-chain mask");

    CHECK(odji_route_parse("host16") == ODJI_ROUTE_HOST_I16, "route host16");
    CHECK(odji_route_parse("host16raw") == ODJI_ROUTE_HOST_I16_RAW, "route host16raw");
    CHECK(odji_route_parse("host8")  == ODJI_ROUTE_HOST_I8,  "route host8");
    CHECK(odji_route_parse("ap8")    == ODJI_ROUTE_AP_S8,    "route ap8");
    CHECK(odji_route_parse("raw")    == ODJI_ROUTE_RAW,      "route raw");
    CHECK(odji_route_parse("3")      == ODJI_ROUTE_RAW,      "route numeric");
    CHECK(odji_route_parse("4")      == ODJI_ROUTE_HOST_I16_RAW, "route numeric 4");
    CHECK(odji_route_parse("nope")   == ODJI_ROUTE_COUNT,    "route bogus");
    CHECK(strcmp(odji_route_label(ODJI_ROUTE_AP_S8), "AP8") == 0, "route label");

    CHECK(odji_ant_mask_for(ODJI_ANT_ANT2, 0) == 0x04, "n3 ant2 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_ANT3, 0) == 0x08, "n3 ant3 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX0, 0) == 0x0c, "n3 rx0 falls back to auto pair");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX0, 1) == 0x01, "g3 rx0 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX1, 1) == 0x02, "g3 rx1 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_DIV, 1) == 0x0c, "div pair mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO01, 1) == 0x03, "mimo01 pair mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO01, 0) == 0x0c, "n3 mimo01 falls back");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO02, 1) == 0x05, "mimo02 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO03, 1) == 0x09, "mimo03 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO12, 1) == 0x06, "mimo12 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO13, 1) == 0x0a, "mimo13 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_COMBINE13, 1) == 0x0a, "combine13 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO02, 0) == 0x0c, "n3 mimo02 falls back");
    CHECK(odji_ant_mask_for(ODJI_ANT_COMBINE, 1) == 0x0c, "combine pair mask");

    CHECK(odji_ant_is_pair(ODJI_ANT_MIMO), "mimo is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_MIMO01), "mimo01 is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_DIV), "div is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_COMBINE), "combine is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_MIMO13), "mimo13 is pair");
    CHECK(!odji_ant_is_pair(ODJI_ANT_ANT2), "ant2 is single");
    CHECK(!odji_ant_is_pair(ODJI_ANT_RX0), "rx0 is single");
    CHECK(!odji_ant_is_pair(ODJI_ANT_AUTO), "auto is a single-chain selection");

    CHECK(odji_ant_role_for(ODJI_ANT_ANT2) == ODJI_ANT_ROLE_SINGLE, "ant2 role single");
    CHECK(odji_ant_role_for(ODJI_ANT_MIMO01) == ODJI_ANT_ROLE_MIMO, "mimo01 role mimo");
    CHECK(odji_ant_role_for(ODJI_ANT_DIV13) == ODJI_ANT_ROLE_DIV, "div13 role div");
    CHECK(odji_ant_role_for(ODJI_ANT_COMBINE02) == ODJI_ANT_ROLE_COMBINE, "combine02 role combine");

    CHECK(odji_ant_mask_valid(0x01) && odji_ant_mask_valid(0x0c), "1/2-bit masks valid");
    CHECK(!odji_ant_mask_valid(0x00) && !odji_ant_mask_valid(0x07) &&
          !odji_ant_mask_valid(0x0f) && !odji_ant_mask_valid(0x10), "0/3/4/out masks invalid");
    CHECK(odji_ant_mask_bits(0x0a) == 2, "mask bit count");
    CHECK(odji_ant_pair_low(0x0a) == 0x02, "pair low bit");
    CHECK(odji_ant_pair_high(0x0a) == 0x08, "pair high bit");
    CHECK(odji_ant_mode_from_mask(0x0a, ODJI_ANT_ROLE_DIV) == ODJI_ANT_DIV13,
          "mask+role canonical mode");

    /* Exhaustive: every single and every pair x role round-trips on G3. */
    static const uint32_t singles[4] = { 0x01, 0x02, 0x04, 0x08 };
    for (int i = 0; i < 4; i++) {
        odji_ant_mode_t m = odji_ant_mode_from_mask(singles[i], ODJI_ANT_ROLE_SINGLE);
        CHECK(m < ODJI_ANT_COUNT && odji_ant_mask_for(m, 1) == singles[i],
              "single mask round-trip");
    }
    static const uint32_t pairs[6] = { 0x03, 0x05, 0x06, 0x09, 0x0a, 0x0c };
    static const odji_ant_role_t roles[3] = {
        ODJI_ANT_ROLE_MIMO, ODJI_ANT_ROLE_DIV, ODJI_ANT_ROLE_COMBINE
    };
    for (int i = 0; i < 6; i++) {
        for (int r = 0; r < 3; r++) {
            odji_ant_mode_t m = odji_ant_mode_from_mask(pairs[i], roles[r]);
            CHECK(m < ODJI_ANT_COUNT && odji_ant_mask_for(m, 1) == pairs[i] &&
                  odji_ant_role_for(m) == roles[r], "pair x role round-trip");
        }
    }

    uint32_t masks[8];
    int n3 = odji_ant_scan_masks(0, masks, 8);
    CHECK(n3 == 2 && masks[0] == 0x04 && masks[1] == 0x08, "n3 scan masks");
    int g3 = odji_ant_scan_masks(1, masks, 8);
    CHECK(g3 == 4 && masks[0] == 0x01 && masks[3] == 0x08, "g3 scan masks");
    int n3p = odji_ant_pair_masks(0, masks, 8);
    CHECK(n3p == 1 && masks[0] == 0x0c, "n3 pair masks");
    int g3p = odji_ant_pair_masks(1, masks, 8);
    CHECK(g3p == 6 && masks[0] == 0x03 && masks[1] == 0x05 && masks[2] == 0x09 &&
          masks[3] == 0x06 && masks[4] == 0x0a && masks[5] == 0x0c, "g3 pair masks");

    /* CMD_SCAN_CH fast path is only valid when every probed chain is ANT2/ANT3. */
    {
        uint32_t m2[8]  = { 0x04u, 0x08u };
        uint32_t m4[8]  = { 0x01u, 0x02u, 0x04u, 0x08u };
        uint32_t m1[8]  = { 0x04u };
        uint32_t mrev[8]= { 0x08u, 0x04u };
        uint32_t mbad[8]= { 0x04u, 0x01u };
        CHECK(odji_ant_scan_is_23(m2, 2) == 1, "scan_is_23 n3");
        CHECK(odji_ant_scan_is_23(m4, 4) == 0, "scan_is_23 g3");
        CHECK(odji_ant_scan_is_23(m1, 1) == 1, "scan_is_23 single");
        CHECK(odji_ant_scan_is_23(mrev, 2) == 1, "scan_is_23 reversed");
        CHECK(odji_ant_scan_is_23(mbad, 2) == 0, "scan_is_23 mixed");
        CHECK(odji_ant_scan_is_23(m4, 0) == 0, "scan_is_23 empty");
        CHECK(odji_ant_scan_is_23(0, 2) == 0, "scan_is_23 null");
    }

    /* Diversity: chain 1 is 10x stronger. */
    static int16_t iq[4096 * 4];
    for (int k = 0; k < 4096; k++) {
        iq[4 * k + 0] = (int16_t)((k & 1) ? 100 : -100);
        iq[4 * k + 1] = (int16_t)((k & 2) ? 100 : -100);
        iq[4 * k + 2] = (int16_t)((k & 1) ? 1000 : -1000);
        iq[4 * k + 3] = (int16_t)((k & 2) ? 1000 : -1000);
    }
    uint64_t p0 = 0, p1 = 0;
    int pick = odji_div_choose(iq, 4096, &p0, &p1);
    CHECK(pick == 1, "div picks stronger chain 1");
    CHECK(p1 > p0, "div power ordering");

    /* Pair stats expose the same powers plus the sign of the cross product. */
    int64_t dot = 0;
    int sign = 0;
    CHECK(odji_pair_stats(iq, 4096, &p0, &p1, &dot, &sign) == 0, "pair stats ok");
    CHECK(p1 > p0 && dot > 0 && sign == 1, "pair stats in-phase stronger lane 1");

    /* Swap amplitudes -> chain 0 wins. */
    for (int k = 0; k < 4096; k++) {
        int16_t t0 = iq[4 * k + 0], t1 = iq[4 * k + 1];
        iq[4 * k + 0] = iq[4 * k + 2]; iq[4 * k + 1] = iq[4 * k + 3];
        iq[4 * k + 2] = t0; iq[4 * k + 3] = t1;
    }
    pick = odji_div_choose(iq, 4096, &p0, &p1);
    CHECK(pick == 0, "div picks stronger chain 0");
    CHECK(p0 > p1, "div power ordering 2");

    /* Combine: in-phase lanes align with +1; anti-phase lanes with -1. */
    static int16_t cbuf[4096 * 4], cout[4096 * 2];
    for (int k = 0; k < 4096; k++) {
        cbuf[4 * k + 0] = (int16_t)((k & 1) ? 1000 : -1000);
        cbuf[4 * k + 1] = (int16_t)((k & 2) ? 1000 : -1000);
        cbuf[4 * k + 2] = cbuf[4 * k + 0];
        cbuf[4 * k + 3] = cbuf[4 * k + 1];
    }
    int32_t cdot = 0;
    int cs = odji_combine_sign(cbuf, 4096, &cdot);
    CHECK(cs == 1 && cdot > 0, "combine in-phase sign");
    odji_combine_i16(cbuf, 4096, cs, cout);
    CHECK(cout[0] == cbuf[0] && cout[1] == cbuf[1], "combine in-phase output");

    for (int k = 0; k < 4096; k++) {
        cbuf[4 * k + 2] = (int16_t)-cbuf[4 * k + 0];
        cbuf[4 * k + 3] = (int16_t)-cbuf[4 * k + 1];
    }
    cs = odji_combine_sign(cbuf, 4096, &cdot);
    CHECK(cs == -1 && cdot < 0, "combine anti-phase sign");
    odji_combine_i16(cbuf, 4096, cs, cout);
    CHECK(cout[0] == cbuf[0] && cout[1] == cbuf[1], "combine anti-phase output");

    /* 90-degree phase offset, unequal amplitudes, independent DC offsets.
     * The quadrature term must add in phase with the stronger lane. */
    CHECK(odji_ant_parse("mrc") == ODJI_ANT_MRC, "MRC has its own mode");
    for (int k = 0; k < 4096; k++) {
        int i = (k & 1) ? 1000 : -1000, q = (k & 2) ? 1000 : -1000;
        cbuf[4*k] = i + 17; cbuf[4*k+1] = q - 35;
        cbuf[4*k+2] = -q / 2 + 11; cbuf[4*k+3] = i / 2 - 5;
    }
    odji_mrc_i16(cbuf, 4096, cout);
    CHECK(cout[0] == -1000 && cout[1] == -1000 && cout[2] == 1000, "MRC phase and gain");
    for (int k = 0; k < 4096; k++) cbuf[4*k] = cbuf[4*k+1] = 0;
    odji_mrc_i16(cbuf, 4096, cout);
    CHECK(cout[0] == 500 && cout[1] == -500, "MRC fallback when first lane is silent");

    check_diversity();
    if (fails) { printf("analog_routes host test: %d FAIL\n", fails); return 1; }
    printf("analog_routes host test: ALL PASS (%d modes, %d G3 pairs)\n",
           (int)ODJI_ANT_COUNT, g3p);
    return 0;
}
