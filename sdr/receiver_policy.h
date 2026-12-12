/* Pure receiver decisions shared by the freestanding daemon and host tests.
 * Clocks are monotonic microseconds. A zero-initialized state starts a session. */
#ifndef ODJI_RECEIVER_POLICY_H
#define ODJI_RECEIVER_POLICY_H
#include <stdint.h>

typedef struct {
    uint64_t last_field_us, last_canvas_us, max_gap_us, auto_since_us, rate_since_us;
    uint32_t fields, published, field_base, canvas_base, field_hz, canvas_hz;
    uint32_t switches;
    int lane_valid, lane, votes;
} odji_rx_state;

/* Keep the wire request unchanged. In LOW, consume one or two 64 KiB
 * transfers per decode step (8.53 ms of samples at either rate). */
static inline uint32_t odji_ap8_block(int low, int half_rate)
{
    return (low ? 0x20000u : 0x180000u) >> !!half_rate;
}

static inline int odji_select_lane(odji_rx_state *s, int q0, int q1,
                                   uint32_t rms0, uint32_t rms1, uint32_t pairs)
{
    int better = rms1 > rms0;
    int margin = pairs >= 4096u ? 4 : 8;
    int decisive = q0 >= 0 && q1 >= 0 && (q0 > q1 + margin || q1 > q0 + margin);
    if (decisive) better = q1 > q0;
    if (!s->lane_valid) {
        s->lane_valid = 1;
        s->lane = better;
    }
    uint64_t current = s->lane ? rms1 : rms0, other = s->lane ? rms0 : rms1;
    /* Require two consecutive wins. Avoid flapping when levels are close,
     * but do not spend another window on a dead receiver. */
    if (better == s->lane || (!decisive && other * 4 <= current * 5)) {
        s->votes = 0;
    } else if (!current || ++s->votes >= 2) {
        s->votes = 0;
        s->lane = better;
        s->switches++;
    }
    return s->lane;
}

static inline void odji_rx_field(odji_rx_state *s, uint64_t now, uint32_t n)
{
    if (!n) return;
    s->fields += n;
    s->last_field_us = now;
    s->auto_since_us = now;
}

static inline void odji_rx_published(odji_rx_state *s, uint64_t now)
{
    if (s->last_canvas_us && now - s->last_canvas_us > s->max_gap_us)
        s->max_gap_us = now - s->last_canvas_us;
    s->last_canvas_us = now;
    s->published++;
}

static inline int odji_rx_live(const odji_rx_state *s, uint64_t now)
{
    return s->last_field_us && now - s->last_field_us < 250000u;
}

static inline int odji_rx_elapsed_ms(uint64_t last, uint64_t now)
{
    if (!last || now < last) return -1;
    uint64_t ms = (now - last) / 1000u;
    return ms > INT32_MAX ? INT32_MAX : (int)ms;
}

static inline int odji_rx_age_ms(const odji_rx_state *s, uint64_t now)
{
    return odji_rx_elapsed_ms(s->last_field_us, now);
}

static inline int odji_rx_canvas_age_ms(const odji_rx_state *s, uint64_t now)
{
    return odji_rx_elapsed_ms(s->last_canvas_us, now);
}

static inline uint32_t odji_rx_max_gap_ms(const odji_rx_state *s, uint64_t now)
{
    uint64_t gap = s->last_canvas_us ? now - s->last_canvas_us : 0;
    if (gap < s->max_gap_us) gap = s->max_gap_us;
    return gap / 1000u > INT32_MAX ? INT32_MAX : (uint32_t)(gap / 1000u);
}

/* In AUTO, probe the next available chain with normal receive windows only
 * after 600 ms without a synchronized field. No pause for a full survey. */
static inline int odji_auto_advance(odji_rx_state *s, uint64_t now)
{
    if (!s->auto_since_us) s->auto_since_us = now;
    if (now - s->auto_since_us < 600000u) return 0;
    s->auto_since_us = now;
    s->switches++;
    return 1;
}

static inline void odji_rx_tick(odji_rx_state *s, uint64_t now)
{
    if (!s->rate_since_us) s->rate_since_us = now;
    uint64_t span = now - s->rate_since_us;
    if (span < 1000000u) return;
    s->field_hz = (uint32_t)(((uint64_t)(s->fields - s->field_base)*1000000u + span/2) / span);
    s->canvas_hz = (uint32_t)(((uint64_t)(s->published - s->canvas_base)*1000000u + span/2) / span);
    s->field_base = s->fields;
    s->canvas_base = s->published;
    s->rate_since_us = now;
}
#endif
