/*
 * trb.h — DWC3 transfer-request-block encoding and endpoint queue model.
 *
 * Two jobs:
 *
 *  1. Build and validate DWC3 TRBs exactly the way the stock Sparrow2 AP
 *     driver does.  The encoding below is not taken from the Synopsys
 *     databook prose; it is read out of the shipped firmware, at
 *     `dwc3_gadget_prepare_one_trb` (ap_bllk.bin 0x11ad0, TRB store at
 *     0x11af4..0x11b1a):
 *
 *         trb->bpl  = buffer
 *         trb->bph  = 0
 *         trb->size = length              (24-bit, no TD-size)
 *         ctrl      = 0x401 | extra        (HWO | 0x400)
 *         if (!chain) ctrl |= 0x802        (| LST | 0x800)
 *         else        ctrl |= 0x004        (| CHN)
 *
 *     So on this core: bit0 HWO, bit1 LST, bit2 CHN, and 0xC00 is set on
 *     every normal TRB the driver emits.  We reproduce that verbatim; a
 *     "cleaner" encoding would be an untested change to the only thing
 *     between us and the wire.
 *
 *  2. Model how many bytes/second an endpoint can actually carry as a
 *     function of queue depth.  This is the part that turns "we measured
 *     25 MB/s" into a prediction you can falsify on the bench tomorrow.
 *
 * Freestanding: no libc, compiles for Cortex-M7 (arm-none-eabi-gcc) and for
 * the host test (gcc).  All lengths are bytes, all times microseconds.
 */
#ifndef ODJI_M7USB_TRB_H
#define ODJI_M7USB_TRB_H

#include <stdint.h>

/* ---- TRB control bits (see header comment for provenance) ---------------- */
#define DWC3_TRB_HWO        (1u << 0)   /* hardware owns this TRB          */
#define DWC3_TRB_LST        (1u << 1)   /* last TRB of a transfer          */
#define DWC3_TRB_CHN        (1u << 2)   /* chain to the next TRB           */
#define DWC3_TRB_CTRL_ALWAYS 0xC00u     /* set on every normal TRB, stock  */
#define DWC3_TRB_CTRL_NORMAL (DWC3_TRB_CTRL_ALWAYS | DWC3_TRB_HWO)

/* Length field is 24 bits; a single TRB can describe up to 16 MiB. */
#define DWC3_TRB_MAX_LEN    0x00ffffffu
#define DWC3_TRB_SIZE        16u

struct dwc3_trb {
    uint32_t bpl;   /* buffer address, low 32 bits  */
    uint32_t bph;   /* buffer address, high 32 bits */
    uint32_t size;  /* [23:0] length, [31:24] TD size (unused by stock) */
    uint32_t ctrl;  /* HWO/LST/CHN/...               */
};

/* ---- TRB ring ------------------------------------------------------------ */

/*
 * A ring of `n` TRBs.  `enq` is the producer index (next TRB the CPU will
 * fill), `deq` the consumer index (oldest TRB still owned by hardware).
 * The stock driver keeps both as u8 fields on the endpoint (ep+0x74 is
 * trb_enqueue, ep+0x5c is the pool pointer), so n <= 256 in practice; the
 * pool default is 64 TRBs (ap_bllk.bin 0x12974: `movs r0,#0x40; lsls r0,#4`
 * -> 1024 bytes = 64 * 16).
 */
struct trb_ring {
    struct dwc3_trb *trb;
    uint32_t         n;
    uint32_t         enq;
    uint32_t         deq;
    uint32_t         in_flight;   /* TRBs with HWO set that we have not retired */
};

void trb_ring_init(struct trb_ring *r, struct dwc3_trb *storage, uint32_t n);

/* TRBs the CPU may fill without overwriting something the core still owns. */
uint32_t trb_ring_free(const struct trb_ring *r);

/*
 * Encode one request of `len` bytes at DMA address `dma` into the ring.
 * Splits into ceil(len / max_chunk) TRBs, CHN on all but the last, LST on
 * the last.  Returns the number of TRBs used, or 0 if the ring cannot hold
 * it (nothing is written in that case).
 */
uint32_t trb_ring_reserve(struct trb_ring *r, uint32_t dma, uint32_t len,
                          uint32_t max_chunk);

/* Retire `count` completed TRBs (the core cleared HWO).  Returns the bytes
 * those TRBs described. */
uint32_t trb_ring_retire(struct trb_ring *r, uint32_t count);

/* Bytes currently described by in-flight TRBs. */
uint32_t trb_ring_inflight_bytes(const struct trb_ring *r);

/* ---- Endpoint throughput model ------------------------------------------ */

/*
 * All of these numbers are ESTIMATES unless marked measured.  The model has
 * one free parameter (latency_us) which is fitted to the on-device
 * measurement in findings/sdr/m7-usb-throughput.md, so it reproduces that
 * measurement by construction and is only predictive about *other* depths.
 *
 *   chunk       bytes per transfer (what the host asks for in one URB and
 *               what the AP hands to one usb_ep_write)
 *   depth       transfers allowed in flight at once
 *   link_mbps   payload MB/s the link can carry with one transfer in flight
 *               and zero latency.  Measured upper bound for a single
 *               DWC3 bulk pipe on this SoC is unknown; 400 MB/s is the
 *               conservative figure for USB3 Gen1 behind an xHCI.
 *   latency_us  per-transfer cost that does NOT overlap with the wire:
 *               host submit -> device task wakeup -> TRB -> event -> host
 *               completion.  Fitted, see above.
 *   overlap     0 = the device serialises transfers (next request only
 *                   starts after the previous completes).  Then depth buys
 *                   nothing and the link idles.
 *               1 = the device keeps `depth` transfers queued, so the wire
 *                   stays busy.
 */
struct ep_model {
    uint32_t chunk;
    uint32_t depth;
    uint32_t link_mbps;
    uint32_t latency_us;
    int      overlap;
};

/* Payload MB/s predicted by the model. */
uint32_t ep_model_mbps(const struct ep_model *m);

/* Microseconds one transfer occupies (wire time only). */
uint32_t ep_model_wire_us(const struct ep_model *m);

#endif /* ODJI_M7USB_TRB_H */
