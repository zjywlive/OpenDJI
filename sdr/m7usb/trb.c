/*
 * trb.c — see trb.h.  Freestanding, no libc, integer only.
 */
#include "trb.h"

static void wr_trb(struct dwc3_trb *t, uint32_t dma, uint32_t len, uint32_t ctrl)
{
    t->bpl  = dma;
    t->bph  = 0u;
    t->size = len & DWC3_TRB_MAX_LEN;
    t->ctrl = ctrl;
}

void trb_ring_init(struct trb_ring *r, struct dwc3_trb *storage, uint32_t n)
{
    uint32_t i;
    r->trb      = storage;
    r->n        = n;
    r->enq      = 0u;
    r->deq      = 0u;
    r->in_flight = 0u;
    for (i = 0u; i < n; i++) {
        wr_trb(&storage[i], 0u, 0u, 0u);   /* HWO clear: CPU owns it */
    }
}

uint32_t trb_ring_free(const struct trb_ring *r)
{
    if (r->n == 0u) return 0u;
    return r->n - r->in_flight;
}

static uint32_t trb_count_for(uint32_t len, uint32_t max_chunk)
{
    if (max_chunk == 0u) max_chunk = DWC3_TRB_MAX_LEN;
    if (max_chunk > DWC3_TRB_MAX_LEN) max_chunk = DWC3_TRB_MAX_LEN;
    if (len == 0u) return 0u;
    return (len + max_chunk - 1u) / max_chunk;
}

uint32_t trb_ring_reserve(struct trb_ring *r, uint32_t dma, uint32_t len,
                          uint32_t max_chunk)
{
    uint32_t need = trb_count_for(len, max_chunk);
    uint32_t i;

    if (need == 0u) return 0u;
    if (need > trb_ring_free(r)) return 0u;   /* never overwrite live TRBs */

    for (i = 0u; i < need; i++) {
        uint32_t off  = i * (max_chunk ? max_chunk : DWC3_TRB_MAX_LEN);
        uint32_t left = len - off;
        uint32_t seg  = left < max_chunk ? left : max_chunk;
        uint32_t ctrl = DWC3_TRB_CTRL_NORMAL;

        if (i + 1u == need) ctrl |= DWC3_TRB_LST;
        else                ctrl |= DWC3_TRB_CHN;

        wr_trb(&r->trb[r->enq], dma + off, seg, ctrl);
        r->enq = (r->enq + 1u) % r->n;
        r->in_flight++;
    }
    return need;
}

uint32_t trb_ring_retire(struct trb_ring *r, uint32_t count)
{
    uint32_t bytes = 0u;
    while (count-- > 0u && r->in_flight > 0u) {
        bytes += r->trb[r->deq].size & DWC3_TRB_MAX_LEN;
        r->trb[r->deq].ctrl = 0u;
        r->deq = (r->deq + 1u) % r->n;
        r->in_flight--;
    }
    return bytes;
}

uint32_t trb_ring_inflight_bytes(const struct trb_ring *r)
{
    uint32_t i, idx, bytes = 0u;
    if (r->n == 0u) return 0u;
    idx = (r->deq + r->n - r->in_flight) % r->n;
    for (i = 0u; i < r->in_flight; i++) {
        bytes += r->trb[idx].size & DWC3_TRB_MAX_LEN;
        idx = (idx + 1u) % r->n;
    }
    return bytes;
}

/* ---- model --------------------------------------------------------------- */

uint32_t ep_model_wire_us(const struct ep_model *m)
{
    /* chunk bytes at link_mbps MB/s -> chunk * 1e6 / (link * 1e6) * 1e6 us
     *   = chunk * 1e6 / link_us_per_mb ... keep it in integers:
     *   us = chunk / (link_mbps * 1e6 bytes/s) * 1e6
     *      = chunk / link_mbps  (bytes / (MB/s) = us, because 1 MB = 1e6 B)
     */
    if (m->link_mbps == 0u) return 0u;
    return m->chunk / m->link_mbps;
}

uint32_t ep_model_mbps(const struct ep_model *m)
{
    uint32_t wire, per, d;

    if (m->chunk == 0u || m->link_mbps == 0u) return 0u;

    wire = ep_model_wire_us(m);
    if (wire == 0u) wire = 1u;

    if (!m->overlap) {
        /* Strictly serialised: one transfer's latency is exposed, always.
         * Depth is irrelevant; this is the regime we measure today. */
        per = wire + m->latency_us;
        if (per == 0u) return m->link_mbps;
        return m->chunk / per;                 /* MB/s (see wire_us) */
    }

    /* Overlapped: `depth` transfers in flight, wire shared.  Throughput is
     * bounded both by the link and by how fast the device can retire one
     * transfer (wire + latency) with `depth` of them outstanding. */
    d   = m->depth ? m->depth : 1u;
    per = wire + m->latency_us;
    {
        uint32_t by_depth = (uint32_t)(((uint64_t)m->chunk * d) / per);
        return by_depth < m->link_mbps ? by_depth : m->link_mbps;
    }
}
