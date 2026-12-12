/*
 * analog_routes.h — antenna modes and demod routes for the ODJI analog stack.
 *
 * This is the single place that maps user-facing choices (AUTO / ANT2 / ANT3 /
 * RX0 / RX1 / every 2-chain pair with MIMO, DIV or COMBINE, and HOST16 / HOST8 /
 * AP8 / RAW) onto the Sparrow2 dump-engine antenna mask, the 64-bit word lane,
 * and the capture/stream command.  The daemon, CLI and analog-menu all use these
 * helpers so the choices stay consistent.
 *
 * The RXDFE has four receive chains on Goggles 3 (RX0..RX1 = RXDFE0/1,
 * ANT2/ANT3 = RXDFE2/3) and two on Goggles N3 (ANT2/ANT3).  The dump engine
 * packs at most two selected chains into the 64-bit DMA word pair, so every
 * capturable combination is either one chain or one of the six 2-chain pairs.
 */
#ifndef ODJI_ANALOG_ROUTES_H
#define ODJI_ANALOG_ROUTES_H

#include <stdint.h>

/* Antenna choices.  RX0/RX1 and all pairs that include them are G3-only. */
typedef enum {
    ODJI_ANT_AUTO = 0,
    ODJI_ANT_ANT2 = 1,       /* 0x04 single */
    ODJI_ANT_ANT3 = 2,       /* 0x08 single */
    ODJI_ANT_RX0  = 3,       /* 0x01 single, G3 */
    ODJI_ANT_RX1  = 4,       /* 0x02 single, G3 */
    ODJI_ANT_MIMO = 5,       /* 0x0c ANT2+ANT3, capture both */
    ODJI_ANT_DIV  = 6,       /* 0x0c ANT2+ANT3, quality-first selection */
    ODJI_ANT_MIMO01 = 7,     /* 0x03 RX0+RX1, capture both, G3 */
    ODJI_ANT_COMBINE = 8,    /* 0x0c ANT2+ANT3, phase-aligned sum */
    ODJI_ANT_DIV01 = 9,      /* 0x03 RX0+RX1, select, G3 */
    ODJI_ANT_COMBINE01 = 10, /* 0x03 RX0+RX1, sum, G3 */
    ODJI_ANT_MIMO02 = 11,    /* 0x05 RX0+ANT2, G3 */
    ODJI_ANT_DIV02 = 12,     /* 0x05 RX0+ANT2, G3 */
    ODJI_ANT_COMBINE02 = 13, /* 0x05 RX0+ANT2, G3 */
    ODJI_ANT_MIMO03 = 14,    /* 0x09 RX0+ANT3, G3 */
    ODJI_ANT_DIV03 = 15,     /* 0x09 RX0+ANT3, G3 */
    ODJI_ANT_COMBINE03 = 16, /* 0x09 RX0+ANT3, G3 */
    ODJI_ANT_MIMO12 = 17,    /* 0x06 RX1+ANT2, G3 */
    ODJI_ANT_DIV12 = 18,     /* 0x06 RX1+ANT2, G3 */
    ODJI_ANT_COMBINE12 = 19, /* 0x06 RX1+ANT2, G3 */
    ODJI_ANT_MIMO13 = 20,    /* 0x0a RX1+ANT3, G3 */
    ODJI_ANT_DIV13 = 21,     /* 0x0a RX1+ANT3, G3 */
    ODJI_ANT_COMBINE13 = 22, /* 0x0a RX1+ANT3, G3 */
    ODJI_ANT_MRC = 23,       /* ANT2+ANT3, complex weighted HOST16 */
    ODJI_ANT_COUNT
} odji_ant_mode_t;

/* What the selected chains are used for. */
typedef enum {
    ODJI_ANT_ROLE_SINGLE = 0,
    ODJI_ANT_ROLE_MIMO = 1,    /* capture both lanes, demod lane 0 */
    ODJI_ANT_ROLE_DIV = 2,     /* measure both, prefer cleaner FM */
    ODJI_ANT_ROLE_COMBINE = 3  /* phase-align and sum both lanes */
} odji_ant_role_t;

/* Demod routes. */
typedef enum {
    ODJI_ROUTE_HOST_I16 = 0, /* raw int16 I/Q -> E3T fm_cvbs_demod (default) */
    ODJI_ROUTE_HOST_I8  = 1, /* int8 I/Q -> E3T fm_cvbs_process_i8          */
    ODJI_ROUTE_AP_S8    = 2, /* AP FM-S8 phase bytes -> E3T baseband stage  */
    ODJI_ROUTE_RAW      = 3, /* capture raw I/Q to file, no live demod      */
    ODJI_ROUTE_HOST_I16_RAW = 4, /* continuous zero-copy int16 I/Q stream   */
    ODJI_ROUTE_COUNT
} odji_route_t;

typedef struct {
    uint32_t    mask;      /* RXDFE_DUMP_CTRL ant_mask */
    uint32_t    word;      /* 0/1 lane in the 64-bit DMA pair */
    uint32_t    pair_mask; /* second lane for MIMO/DIV/COMBINE (0 = single) */
    const char *name;
    const char *label;
    uint32_t    role;      /* odji_ant_role_t */
} odji_ant_desc_t;

/* Parse a mode name ("auto", "ant2", "mimo", "div01", "combine13", ...),
 * a raw mask ("0x05", "mask:0x05", "div:0x05"), or a decimal index.
 * Returns ODJI_ANT_COUNT on failure. */
odji_ant_mode_t odji_ant_parse(const char *s);
const char *odji_ant_name(odji_ant_mode_t mode);
const char *odji_ant_label(odji_ant_mode_t mode);
const char *odji_ant_role_name(odji_ant_role_t role);
odji_ant_role_t odji_ant_role_for(odji_ant_mode_t mode);

/* Parse "host16", "host16raw", "host8", "ap8", "raw" or a decimal index. */
odji_route_t odji_route_parse(const char *s);
const char *odji_route_name(odji_route_t route);
const char *odji_route_label(odji_route_t route);

/* Antenna descriptor for a mode.  g3 selects the 4-chain map; on N3 only
 * ANT2/ANT3 exist and modes touching RX0/RX1 fall back to AUTO. */
const odji_ant_desc_t *odji_ant_desc(odji_ant_mode_t mode, int g3);

uint32_t odji_ant_mask_for(odji_ant_mode_t mode, int g3);
uint32_t odji_ant_word_for(odji_ant_mode_t mode);

/* Masks to probe for AUTO selection, in scan order.  Returns count. */
int odji_ant_scan_masks(int g3, uint32_t *masks, int max_masks);

/* True when every probed mask is ANT2 (0x04) or ANT3 (0x08), so a single
 * CMD_SCAN_CH capture can measure both chains.  Empty list is false. */
int odji_ant_scan_is_23(const uint32_t *masks, int n);

/* Every capturable 2-chain pair, in ascending mask order.  N3 has one
 * (0x0c), G3 has all six.  Returns count. */
int odji_ant_pair_masks(int g3, uint32_t *masks, int max_masks);

/* True if mask selects exactly one or two RXDFE chains (bits 0..3). */
int odji_ant_mask_valid(uint32_t mask);
int odji_ant_mask_bits(uint32_t mask);
uint32_t odji_ant_pair_low(uint32_t mask);
uint32_t odji_ant_pair_high(uint32_t mask);

/* Canonical mode for a raw mask plus a role.  A single-bit mask ignores the
 * role; a two-bit mask maps to the matching MIMO/DIV/COMBINE entry. */
odji_ant_mode_t odji_ant_mode_from_mask(uint32_t mask, odji_ant_role_t role);

/* Short-window FM quality proxy for one lane of [I0,Q0,I1,Q1].
 * 0..100 measures correlation of varying phase increments, not video lock
 * or calibrated RF SNR. Returns -1 on bad input or fewer than 256 pairs. */
int odji_iq_quality(const int16_t *iq, uint32_t npairs, unsigned lane);

/* Selection diversity over a 2x2 int16 I/Q buffer (8 bytes per sample pair:
 * word0 = chain 0 [I,Q], word1 = chain 1 [I,Q]).  Returns 0 or 1 for the
 * cleaner chain, breaking near ties by power. out_pow0/out_pow1 are the
 * DC-removed power sums independently of the choice. */
int odji_div_choose(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1);

/* Combined per-lane statistics for the same 2x2 layout: DC-removed powers and
 * the cross-lane dot product.  Returns 0 on success, -1 on bad input.
 * out_sign is +1 for in-phase lanes and -1 for anti-phase lanes. */
int odji_pair_stats(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1,
                    int64_t *out_dot, int *out_sign);

/* Phase-coherent equal-gain combiner for two 2x2 lanes.  The two RXDFE chains
 * share the same LO, so a 0/180-degree sign alignment is enough; this is not a
 * full per-sample MRC (which would need calibrated phase/gain per chain). */
int  odji_combine_sign(const int16_t *iq, uint32_t npairs, int32_t *out_dot);
void odji_combine_i16(const int16_t *iq, uint32_t npairs, int sign, int16_t *out_iq);

/* MRC with guard against incoherent or very unequal lanes. preferred is the
 * fallback lane (0 or 1), or -1 for automatic selection. Return 2 for MRC,
 * 0/1 for a single DC-corrected lane, -1 for invalid inputs. In-place OK. */
int odji_mrc_i16_selected(const int16_t *iq, uint32_t npairs,
                          int preferred, int16_t *out_iq);

/* Same operation with automatic fallback. */
void odji_mrc_i16(const int16_t *iq, uint32_t npairs, int16_t *out_iq);

/* True if the mode captures a two-chain pair (any MIMO/ DIV/COMBINE xx). */
int odji_ant_is_pair(odji_ant_mode_t mode);

#endif /* ODJI_ANALOG_ROUTES_H */
