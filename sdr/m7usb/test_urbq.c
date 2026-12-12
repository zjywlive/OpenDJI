/*
 * test_urbq.c — host unit tests for the usbfs depth-N pipeline, plus a
 * discrete-event simulation that checks the analytic model in trb.h.
 *
 *   gcc -O2 -Wall -Wextra -I. urbq.c test_urbq.c -o test_urbq && ./test_urbq
 *
 * The simulation is the honest part: it does not call ep_model_mbps(), it
 * replays the same submit/reap discipline the tool uses against a device
 * with programmable latency, and only then compares the two.
 */
#include <stdio.h>
#include <string.h>
#include "urbq.h"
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

/* --- queue invariants ---------------------------------------------------- */

static void test_queue(void)
{
    struct urbq_slot slots[8];
    uint8_t bufs[8][64];
    struct urbq q;
    uint32_t i;

    memset(slots, 0, sizeof(slots));
    for (i = 0; i < 8; i++) {
        slots[i].data = bufs[i];
        slots[i].cap  = 64;
    }
    urbq_init(&q, slots, 8);

    /* Fill to depth. */
    for (i = 0; i < 8; i++) {
        struct urbq_slot *s = urbq_next(&q);
        CHECK(s != 0, "slot %u must be available", i);
        s->len = 64;
        urbq_submitted(&q, s);
    }
    CHECK(urbq_high_water(&q) == 8, "high water 8, got %u", urbq_high_water(&q));
    CHECK(urbq_next(&q) == 0, "must refuse to exceed depth");

    /* A stale or duplicated cookie must not free anything. */
    CHECK(urbq_reaped(&q, 99, 64) == 0, "unknown cookie must be rejected");
    CHECK(urbq_reaped(&q, 3, 64) != 0, "cookie 3 must reap");
    CHECK(urbq_reaped(&q, 3, 64) == 0, "double reap must be rejected");
    CHECK(urbq_bytes(&q) == 64, "only one transfer accounted");

    /* The freed slot is the one handed out next, and it is not in flight. */
    {
        struct urbq_slot *s = urbq_next(&q);
        CHECK(s != 0, "a slot is free again");
        CHECK(!s->in_flight, "handed-out slot must not be in flight");
    }

    /* Drain everything. */
    for (i = 0; i < 8; i++) urbq_reaped(&q, i, 64);
    CHECK(q.in_flight == 0, "drained, got %u in flight", q.in_flight);
}

/* --- discrete-event device simulation ------------------------------------ */

/*
 * `soft_serial` = 1 models a device whose per-transfer software cost is CPU
 * work that cannot overlap anything: the next transfer starts only after the
 * previous one's software stage AND wire time are done.  Then throughput is
 * chunk/(L+wire) at any depth.
 *
 * `soft_serial` = 0 models L as a *latency* that overlaps the wire: the
 * software stage of transfer i+1 runs while transfer i is on the link, so
 * the wire stays busy and throughput is min(link, depth*chunk/(L+wire)).
 *
 * Returns payload MB/s over `horizon_us`.
 */
static uint32_t simulate(uint32_t depth, uint32_t chunk, uint32_t link_mbps,
                         uint32_t latency_us, uint32_t horizon_us,
                         int soft_serial)
{
    struct urbq_slot slots[64];
    uint8_t dummy[64];
    struct urbq q;
    uint64_t finish[64];
    uint64_t device_free = 0, soft_free = 0, now = 0, bytes = 0;
    uint32_t wire = chunk / link_mbps;
    uint32_t i;

    if (depth > 64) depth = 64;
    for (i = 0; i < depth; i++) {
        slots[i].data = dummy;
        slots[i].cap  = chunk;
        finish[i] = 0;
    }
    urbq_init(&q, slots, depth);

    for (;;) {
        /* Reap everything whose completion time has passed. */
        uint64_t next = (uint64_t)-1;
        for (i = 0; i < depth; i++) {
            if (slots[i].in_flight && finish[i] <= now) {
                urbq_reaped(&q, i, chunk);
                bytes += chunk;
            }
            if (slots[i].in_flight && finish[i] > now && finish[i] < next)
                next = finish[i];
        }
        /* Submit as deep as the discipline allows. */
        while (q.in_flight < depth) {
            struct urbq_slot *s = urbq_next(&q);
            uint64_t start, done;
            if (!s) break;
            if (soft_serial) {
                start = now;
                if (soft_free > start) start = soft_free;
                if (device_free > start) start = device_free;
                done = start + latency_us + wire;
                soft_free = done;
            } else {
                start = now + latency_us;        /* software overlaps */
                if (device_free > start) start = device_free;
                done = start + wire;
            }
            device_free = done;
            finish[s->cookie] = done;
            s->len = chunk;
            urbq_submitted(&q, s);
            if (done < next) next = done;
        }
        if (next == (uint64_t)-1 || next > horizon_us) break;
        now = next;
    }
    /* MB/s = bytes / horizon_us  (bytes/us == MB/s) */
    return (uint32_t)(bytes / (horizon_us ? horizon_us : 1u));
}

static void test_simulation(void)
{
    const uint32_t chunk = 65536u, link = 400u, lat = 2290u, horizon = 4000000u;
    uint32_t d;

    /* Serialised device: depth must be worth nothing.  This is the
     * prediction that the first bench run falsifies or confirms. */
    uint32_t base = simulate(1u, chunk, link, lat, horizon, 1);
    CHECK(base >= 24u && base <= 27u,
          "serialised simulation must land on the measured 25 MB/s, got %u",
          base);
    for (d = 2u; d <= 32u; d *= 2u) {
        uint32_t got = simulate(d, chunk, link, lat, horizon, 1);
        CHECK(got == base, "serialised depth %u gave %u, want %u", d, got, base);
    }

    /* Pipelined device: throughput must track the analytic model. */
    for (d = 1u; d <= 16u; d *= 2u) {
        struct ep_model m = { chunk, d, link, lat, 1 };
        uint32_t sim = simulate(d, chunk, link, lat, horizon, 0);
        uint32_t ana = ep_model_mbps(&m);
        uint32_t tol = ana / 8u + 2u;
        CHECK(sim + tol >= ana && sim <= ana + tol,
              "depth %u: simulation %u vs model %u", d, sim, ana);
    }

    printf("\n  simulated 64 KiB chunks, 2.29 ms software cost\n");
    printf("  depth   serialised   pipelined\n");
    for (d = 1u; d <= 32u; d *= 2u) {
        printf("  %5u   %7u MB/s  %7u MB/s\n", d,
               simulate(d, chunk, link, lat, horizon, 1),
               simulate(d, chunk, link, lat, horizon, 0));
    }
}

int main(void)
{
    test_queue();
    test_simulation();
    printf("\n%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
