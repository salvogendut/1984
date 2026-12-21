#include "gate_array.h"

#include <assert.h>
#include <string.h>

static void expect_pixels(u8 mode, u8 value, const u8 expected[8]) {
    u8 actual[8];
    ga_decode_byte(mode, value, actual);
    assert(memcmp(actual, expected, sizeof(actual)) == 0);
}

static void test_mode_decoding(void) {
    static const u8 zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    static const u8 mode0_ff[8] = {15, 15, 15, 15, 15, 15, 15, 15};
    static const u8 mode1_88[8] = {3, 3, 0, 0, 0, 0, 0, 0};
    static const u8 mode2_81[8] = {1, 0, 0, 0, 0, 0, 0, 1};
    static const u8 mode3_left1[8] = {1, 1, 1, 1, 0, 0, 0, 0};
    static const u8 mode3_right1[8] = {0, 0, 0, 0, 1, 1, 1, 1};
    static const u8 mode3_left2[8] = {2, 2, 2, 2, 0, 0, 0, 0};
    static const u8 mode3_right2[8] = {0, 0, 0, 0, 2, 2, 2, 2};
    static const u8 mode3_both3[8] = {3, 3, 3, 3, 3, 3, 3, 3};

    expect_pixels(0, 0x00, zero);
    expect_pixels(0, 0xFF, mode0_ff);
    expect_pixels(1, 0x88, mode1_88);
    expect_pixels(2, 0x81, mode2_81);

    expect_pixels(3, 0x80, mode3_left1);
    expect_pixels(3, 0x40, mode3_right1);
    expect_pixels(3, 0x08, mode3_left2);
    expect_pixels(3, 0x04, mode3_right2);
    expect_pixels(3, 0xCC, mode3_both3);
    expect_pixels(3, 0x33, zero);
}

static void test_pen_selection(void) {
    GateArray ga = {0};
    ga_init(&ga);

    ga_write(&ga, 0x0F);
    assert(ga.selected_pen == 15);

    ga_write(&ga, 0x10);
    assert(ga.selected_pen == 16);

    ga_write(&ga, 0x1F);
    assert(ga.selected_pen == 16);
    ga_write(&ga, 0x40 | 0x0B);
    assert(ga.ink[16] == 0x0B);

    ga_write(&ga, 0x20);
    assert(ga.selected_pen == 0);
}

static void test_mode_latch_is_separate_from_hsync(void) {
    GateArray ga = {0};
    ga_init(&ga);

    ga_write(&ga, 0x80 | 3);
    assert(ga.requested_mode == 3);
    assert(ga.screen_mode == 1);

    ga_hsync(&ga);
    assert(ga.screen_mode == 1);

    ga_latch_mode(&ga);
    assert(ga.screen_mode == 3);
}

static void test_ink_changes_by_pen(void) {
    GateArray ga = {0};
    u8 pens[16];
    u32 out[16];
    ga_init(&ga);
    ga_write(&ga, 2);
    ga_write(&ga, 0x54); /* black */
    ga_write(&ga, 3);
    ga_write(&ga, 0x54);
    memset(pens, 3, sizeof(pens));
    pens[10] = pens[11] = 2; /* same RGB, different pen */

    ga_begin_ink_write(&ga, 0x52, 12); /* OUT (C),r, green */
    assert(!ga_ink_change_tick(&ga));
    assert(!ga_ink_change_tick(&ga));
    assert(ga_ink_change_tick(&ga));
    assert(ga.resolved_ink[3] == 0);
    ga_render_ink_change(&ga, pens, out);
    for (int i = 0; i < 16; i++)
        assert(out[i] == (i >= 8 && pens[i] == 3 ? 0x00ff00 : 0));
    ga_write(&ga, 0x52);
    assert(ga.resolved_ink[3] == 0x00ff00);
    assert(!ga_ink_change_tick(&ga));

    /* OUTI completes its port write before the affected character. */
    ga.plus_timing = true;
    ga_begin_ink_write(&ga, 0x4c, 16);
    for (int i = 0; i < 4; i++) assert(!ga_ink_change_tick(&ga));
    ga_write(&ga, 0x4c);
    assert(ga_ink_change_tick(&ga));
    ga_render_ink_change(&ga, pens, out);
    for (int i = 0; i < 16; i++)
        assert(out[i] == (pens[i] == 2 ? 0 : i < 5 ? 0x00ff00 : 0xff0000));
}

static void test_border_ink_change(void) {
    GateArray ga = {0};
    u32 out[16];
    ga_init(&ga);
    ga.screen_mode = 2;
    ga_write(&ga, 16);
    ga_write(&ga, 0x54);
    ga_begin_ink_write(&ga, 0x4b, 8);
    assert(!ga_ink_change_tick(&ga));
    assert(!ga_ink_change_tick(&ga));
    ga_write(&ga, 0x4b);
    assert(ga_ink_change_tick(&ga));
    ga_render_ink_change(&ga, NULL, out);
    for (int i = 0; i < 16; i++)
        assert(out[i] == (i < 9 ? 0 : 0xffffff));
}

static void test_hsync_phase(void) {
    GateArray ga = {0};
    assert(ga_hsync_clock(&ga, true, false));
    assert(!ga_hsync_clock(&ga, false, false));
    assert(!ga_hsync_clock(&ga, true, true));
    assert(ga_hsync_clock(&ga, false, true));
    assert(!ga_hsync_clock(&ga, false, true));
}

int main(void) {
    test_mode_decoding();
    test_pen_selection();
    test_mode_latch_is_separate_from_hsync();
    test_ink_changes_by_pen();
    test_border_ink_change();
    test_hsync_phase();
    return 0;
}
