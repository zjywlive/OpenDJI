/*
 * test_trb.c — host unit tests for the DWC3 TRB ring and the throughput model.
 *
 *   gcc -O2 -Wall -Wextra -I. trb.c test_trb.c -o test_trb && ./test_trb
 *
 * These tests pin three things that must not silently drift:
 *   - the TRB control word matches what the stock AP driver writes,
 *   - the ring never hands the core a TRB it still owns,
 *   - the model reproduces the measured 25.5 MB/s and predicts the
 *     depth-vs-throughput curve the bench plan is built on.
 */
#include <stdio.h>
#include <string.h>
#include "trb.h"

static int failures;
static int checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* --- 1. encoding --------------------------------------------------------- */

static void test_encoding(void)
{
    struct dwc3_trb t[4];
    struct trb_ring r;

    trb_ring_init(&r, t, 4u);

    /* One 64 KiB request, no split: exactly one TRB, LST set, no CHN. */
    CHECK(trb_ring_reserve(&r, 0x731d8000u, 65536u, 65536u) == 1u, "1 trb");
    CHECK(t[0].bpl  == 0x731d8000u, "bpl");
    CHECK(t[0].bph  == 0u, "bph");
    CHECK(t[0].size == 65536u, "size");
    CHECK(t[0].ctrl == 0xC03u, "ctrl=%#x want 0xC03 (HWO|LST|0xC00)",
          t[0].ctrl);

    /* 8 KiB request split at 2 KiB: 4 TRBs, CHN on the first three. */
    trb_ring_init(&r, t, 4u);
    CHECK(trb_ring_reserve(&r, 0x1000u, 8192u, 2048u) == 4u, "4 trbs");
    CHECK(t[0].ctrl == 0xC05u, "chained ctrl=%#x want 0xC05", t[0].ctrl);
    CHECK(t[1].ctrl == 0xC05u, "chained ctrl");
    CHECK(t[2].ctrl == 0xC05u, "chained ctrl");
    CHECK(t[3].ctrl == 0xC03u, "last ctrl=%#x want 0xC03", t[3].ctrl);
    CHECK(t[0].size == 2048u && t[3].size == 2048u, "segment sizes");
    CHECK(t[0].bpl == 0x1000u && t[3].bpl == 0x1000u + 3u * 2048u, "addresses");
}

/* --- 2. ring discipline -------------------------------------------------- */

static void test_ring(void)
{
    struct dwc3_trb t[8];
    struct trb_ring r;

    trb_ring_init(&r, t, 8u);
    CHECK(trb_ring_free(&r) == 8u, "empty ring is all free");

    /* Fill it. */
    for (int i = 0; i < 8; i++)
        CHECK(trb_ring_reserve(&r, (uint32_t)i * 1024u, 1024u, 1024u) == 1u,
              "reserve %d", i);
    CHECK(trb_ring_free(&r) == 0u, "full ring has no free TRB");

    /* A 9th reservation must be refused and must not touch memory. */
    CHECK(trb_ring_reserve(&r, 0xdeadbeefu, 1024u, 1024u) == 0u,
          "must refuse to overwrite a live TRB");
    CHECK(t[0].bpl == 0u, "refused reserve must not write");

    /* Retire 4: the freed TRBs are the *oldest*, and bytes add up. */
    CHECK(trb_ring_retire(&r, 4u) == 4096u, "retire 4 x 1 KiB");
    CHECK(trb_ring_free(&r) == 4u, "half free");
    CHECK(trb_ring_inflight_bytes(&r) == 4096u, "4 KiB still in flight");

    /* Wrap: 4 more reservations take enq past the end. */
    for (int i = 0; i < 4; i++)
        CHECK(trb_ring_reserve(&r, 0x8000u + (uint32_t)i * 1024u, 1024u, 1024u)
                  == 1u, "wrap reserve %d", i);
    CHECK(r.enq == 4u, "enq wrapped to 4, got %u", r.enq);
    CHECK(trb_ring_free(&r) == 0u, "full again");

    /* Retire everything. */
    CHECK(trb_ring_retire(&r, 8u) == 8192u, "retire all");
    CHECK(trb_ring_free(&r) == 8u, "empty again");
    CHECK(trb_ring_inflight_bytes(&r) == 0u, "nothing in flight");
}

/* --- 3. model ------------------------------------------------------------ */

static void test_model(void)
{
    /* The fit: chunk 64 KiB, one in flight, serialised, 25.5 MB/s measured.
     * 64 KiB / 2.45 ms = 26.1 MB/s; the model's latency is chosen so that
     * depth=1, overlap=0 lands on the measured 25 MB/s. */
    struct ep_model m = { 65536u, 1u, 400u, 2290u, 0 };
    uint32_t got = ep_model_mbps(&m);
    CHECK(got >= 24u && got <= 27u,
          "serialised model must reproduce the measured 25 MB/s, got %u", got);

    /* Serialised: depth must not matter (that is the whole point of the
     * first bench experiment). */
    for (uint32_t d = 1u; d <= 32u; d *= 2u) {
        m.depth = d;
        CHECK(ep_model_mbps(&m) == got, "serialised depth %u changed to %u",
              d, ep_model_mbps(&m));
    }

    /* Overlapped: monotone in depth, saturating at the link rate. */
    m.overlap = 1;
    uint32_t prev = 0u;
    for (uint32_t d = 1u; d <= 64u; d *= 2u) {
        m.depth = d;
        uint32_t now = ep_model_mbps(&m);
        CHECK(now >= prev, "overlap not monotone at depth %u", d);
        CHECK(now <= m.link_mbps, "overlap exceeded link at depth %u", d);
        prev = now;
    }
    m.depth = 64u;
    CHECK(ep_model_mbps(&m) == m.link_mbps, "deep queue must saturate the link");

    /* Small chunks cannot reach the link within the 64-TRB pool budget:
     * that is the 2 KiB-bounce-buffer failure mode.  64 transfers in flight
     * x 2 KiB / 2.29 ms = 56 MB/s, against 400 for 64 KiB chunks. */
    struct ep_model small = { 2048u, 64u, 400u, 2290u, 1 };
    CHECK(ep_model_mbps(&small) < 60u,
          "2 KiB chunks at the 64-TRB pool limit must stay slow, got %u",
          ep_model_mbps(&small));

    /* And the wire time for 64 KiB at 400 MB/s is 163 us. */
    struct ep_model w = { 65536u, 1u, 400u, 0u, 0 };
    CHECK(ep_model_wire_us(&w) == 163u, "wire_us=%u want 163",
          ep_model_wire_us(&w));
}

static void print_table(void)
{
    struct ep_model m = { 65536u, 1u, 400u, 2290u, 0 };
    printf("\n  chunk=64 KiB, latency=2.29 ms (fitted), link=400 MB/s\n");
    printf("  depth   serialised   overlapped\n");
    for (uint32_t d = 1u; d <= 64u; d *= 2u) {
        m.depth = d;
        m.overlap = 0;
        uint32_t a = ep_model_mbps(&m);
        m.overlap = 1;
        uint32_t b = ep_model_mbps(&m);
        printf("  %5u   %7u MB/s  %7u MB/s\n", d, a, b);
    }

    /* The other lever: if the 2.29 ms is a fixed per-transfer cost (task
     * wakeup, one request slot, one bounce buffer), it amortises over a
     * bigger chunk.  This is the table the chunk experiment tests. */
    printf("\n  depth=1, latency=2.29 ms, link=400 MB/s -- chunk sweep\n");
    printf("  chunk        wire    serialised\n");
    for (uint32_t c = 65536u; c <= 1572864u; c *= 2u) {
        struct ep_model s = { c, 1u, 400u, 2290u, 0 };
        printf("  %7u B  %6u us  %7u MB/s\n", c, ep_model_wire_us(&s),
               ep_model_mbps(&s));
    }
}

int main(void)
{
    test_encoding();
    test_ring();
    test_model();
    print_table();
    printf("\n%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
