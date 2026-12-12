/*
 * urbq.h — a depth-N bulk-IN pipeline for Linux usbfs, as a testable state
 * machine.
 *
 * Why this exists: the measured 25.5 MB/s on the Sparrow2 `usb0bulk10` pipe
 * is reached with exactly one transfer in flight (see
 * findings/sdr/m7-usb-throughput.md).  Before blaming the device, the host
 * must be able to put N transfers in flight without ever handing the kernel
 * a buffer it still owns.  That invariant is what this file is about; the
 * ioctl calls live in the tool, so the logic can be unit-tested on the host
 * with no hardware and no kernel.
 *
 * The rule: a buffer may only be submitted while it is not in flight, and a
 * reaped URB must be matched back to the buffer it was submitted with.  With
 * `depth` buffers and at most `depth` URBs in flight, that is a bijection,
 * so the queue is a ring and the bookkeeping is exact.
 *
 * Freestanding: no libc.
 */
#ifndef ODJI_M7USB_URBQ_H
#define ODJI_M7USB_URBQ_H

#include <stdint.h>

/* One queued URB.  `cookie` is what the URB's usercontext carries, so the
 * completion can be mapped back to this slot without trusting the pointer
 * the kernel hands back. */
struct urbq_slot {
    uint8_t *data;
    uint32_t cap;        /* buffer capacity in bytes                  */
    uint32_t len;        /* requested length for the current submission */
    uint32_t cookie;
    int      in_flight;
};

struct urbq {
    struct urbq_slot *slot;
    uint32_t depth;
    uint32_t head;        /* next slot to submit            */
    uint32_t in_flight;   /* URBs currently owned by the kernel */
    uint32_t submits;
    uint32_t reaps;
    uint64_t bytes;
    uint32_t high_water;
};

void urbq_init(struct urbq *q, struct urbq_slot *slots, uint32_t depth);

/* Slot to submit next, or NULL when the queue is already `depth` deep.
 * The caller fills slot->len (<= cap) and submits it. */
struct urbq_slot *urbq_next(struct urbq *q);

/* Mark the slot returned by urbq_next() as submitted. */
void urbq_submitted(struct urbq *q, struct urbq_slot *s);

/* Completion: `cookie` comes from the reaped URB.  Returns the slot, or NULL
 * if the cookie does not match anything in flight (a real bug: double reap,
 * stale cookie, or a slot handed out twice).  `actual` bytes are accounted. */
struct urbq_slot *urbq_reaped(struct urbq *q, uint32_t cookie, uint32_t actual);

/* Bytes completed so far, and how deep the pipeline actually got. */
uint64_t urbq_bytes(const struct urbq *q);
uint32_t urbq_high_water(const struct urbq *q);

#endif /* ODJI_M7USB_URBQ_H */
