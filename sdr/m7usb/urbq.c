/*
 * urbq.c — see urbq.h.  Freestanding, integer only.
 */
#include "urbq.h"

void urbq_init(struct urbq *q, struct urbq_slot *slots, uint32_t depth)
{
    uint32_t i;
    q->slot      = slots;
    q->depth     = depth;
    q->head      = 0u;
    q->in_flight = 0u;
    q->submits   = 0u;
    q->reaps     = 0u;
    q->bytes     = 0u;
    q->high_water = 0u;
    for (i = 0u; i < depth; i++) {
        slots[i].len       = 0u;
        slots[i].cookie    = i;
        slots[i].in_flight = 0;
    }
}

struct urbq_slot *urbq_next(struct urbq *q)
{
    uint32_t i;

    if (q->depth == 0u || q->in_flight >= q->depth) return 0;

    /* The ring guarantees that the slot at `head` is not in flight: at most
     * `depth` slots exist and at most `depth` can be in flight, and `head`
     * only advances when a slot is submitted.  Scan anyway and refuse rather
     * than alias - a double submit would corrupt the stream silently, and
     * this costs nothing at these rates. */
    for (i = 0u; i < q->depth; i++) {
        uint32_t idx = (q->head + i) % q->depth;
        if (!q->slot[idx].in_flight) {
            q->head = (idx + 1u) % q->depth;
            return &q->slot[idx];
        }
    }
    return 0;
}

void urbq_submitted(struct urbq *q, struct urbq_slot *s)
{
    if (s == 0 || s->in_flight) return;
    s->in_flight = 1;
    q->in_flight++;
    q->submits++;
    if (q->in_flight > q->high_water) q->high_water = q->in_flight;
}

struct urbq_slot *urbq_reaped(struct urbq *q, uint32_t cookie, uint32_t actual)
{
    uint32_t i;

    if (q->depth == 0u) return 0;
    for (i = 0u; i < q->depth; i++) {
        struct urbq_slot *s = &q->slot[i];
        if (s->cookie == cookie && s->in_flight) {
            s->in_flight = 0;
            if (q->in_flight > 0u) q->in_flight--;
            q->reaps++;
            q->bytes += actual;
            return s;
        }
    }
    return 0;   /* unknown or already-reaped cookie */
}

uint64_t urbq_bytes(const struct urbq *q)
{
    return q->bytes;
}

uint32_t urbq_high_water(const struct urbq *q)
{
    return q->high_water;
}
