/* Host-only scheduling checks. All times below are synthetic microseconds. */
#include <assert.h>
#include <stdio.h>
#include "receiver_policy.h"

int main(void)
{
    odji_rx_state s = {0};
    assert(odji_rx_age_ms(&s, 3000000) == -1);
    assert(!odji_rx_live(&s, 3000000));
    assert(odji_rx_canvas_age_ms(&s, 3000000) == -1);
    assert(odji_rx_elapsed_ms(2, 1) == -1);
    assert(odji_rx_elapsed_ms(1, UINT64_MAX) == INT32_MAX);
    assert(odji_ap8_block(0, 0) == 0x180000);
    assert(odji_ap8_block(1, 0) == 0x20000);
    assert(odji_ap8_block(1, 1) == 0x10000);
    assert(odji_ap8_block(0, 1) == 0xc0000);

    /* First choice, noisy power spikes, a sustained improvement, then a loss. */
    assert(odji_select_lane(&s, 70, 3, 100, 400, 8192) == 0);
    assert(odji_select_lane(&s, 50, 52, 100, 108, 8192) == 0);
    assert(odji_select_lane(&s, 26, 54, 100, 90, 8192) == 0);
    assert(odji_select_lane(&s, 55, 28, 100, 90, 8192) == 0);
    assert(odji_select_lane(&s, 26, 54, 100, 90, 8192) == 0);
    assert(odji_select_lane(&s, 26, 54, 100, 90, 8192) == 1);
    assert(s.switches == 1);
    assert(odji_select_lane(&s, 75, 0, 128, 0, 8192) == 0);
    assert(s.switches == 2);

    /* No forced rescan at the old 90-loop boundary. A temporary dropout
     * holds the image and the current antenna. */
    s = (odji_rx_state){0};
    odji_rx_tick(&s, 1000000);
    for (unsigned i = 0; i < 200; i++) {
        uint64_t t = 1000000 + 20000 * i;
        odji_rx_tick(&s, t);
        odji_rx_field(&s, t, 1);
        odji_rx_published(&s, t);
        assert(!odji_auto_advance(&s, t));
    }
    odji_rx_tick(&s, 5000000);
    assert(s.field_hz == 50 && s.canvas_hz == 50);
    assert(odji_rx_live(&s, 5229999));
    assert(!odji_rx_live(&s, 5230000));
    assert(!odji_auto_advance(&s, 5230000));
    assert(odji_auto_advance(&s, 5700000));
    assert(!odji_auto_advance(&s, 5701000));
    assert(odji_auto_advance(&s, 6400000));
    odji_rx_tick(&s, 7000000);
    assert(s.field_hz == 0 && s.canvas_hz == 0);
    assert(odji_rx_max_gap_ms(&s, 7000000) == 2020);
    odji_rx_field(&s, 7010000, 5);
    assert(!odji_auto_advance(&s, 7010000));
    assert(odji_rx_age_ms(&s, 7010000) == 0);
    assert(odji_rx_canvas_age_ms(&s, 7010000) == 2030);
    odji_rx_published(&s, 7020000);
    assert(odji_rx_max_gap_ms(&s, 7030000) == 2040);
    assert(s.published == 201 && s.fields == 205);
    assert(s.switches == 2);
    puts("receiver policy: PASS");
    return 0;
}
