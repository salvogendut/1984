#include "gate_array.h"
#include <string.h>

/* Standard CPC hardware palette — 32 colours, RGB888.
 * Values from caprice32 colours_rgb[][3] × 255. */
const u32 ga_hw_palette[32] = {
    0x808080, 0x808080, 0x00FF80, 0xFFFF80,
    0x000080, 0xFF0080, 0x008080, 0xFF8080,
    0xFF0080, 0xFFFF80, 0xFFFF00, 0xFFFFFF,
    0xFF0000, 0xFF00FF, 0xFF8000, 0xFF80FF,
    0x000080, 0x00FF80, 0x00FF00, 0x00FFFF,
    0x000000, 0x0000FF, 0x008000, 0x0080FF,
    0x800080, 0x80FF80, 0x80FF00, 0x80FFFF,
    0x800000, 0x8000FF, 0x808000, 0x8080FF,
};

/* Map a colour RGB through the active monochrome tint. MONO_OFF returns
 * rgb unchanged so the cold path is a single compare + branch. */
static u32 apply_mono(u32 rgb, MonoMode m) {
    if (m == MONO_OFF) return rgb;
    u32 r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
    /* Rec. 601 luma; matches display_apply_greyscale in src/display.c. */
    u32 L = (306u * r + 601u * g + 117u * b) >> 10;
    if (L > 255) L = 255;
    switch (m) {
        case MONO_GREEN: return L << 8;                            /* 0,L,0 */
        case MONO_AMBER: return (L << 16) | ((L * 3 / 4) << 8);    /* L,0.75L,0 */
        case MONO_WHITE: return (L << 16) | (L << 8) | L;
        default:         return rgb;
    }
}

void ga_refresh_palette(GateArray *ga) {
    for (int i = 0; i < GA_NUM_INKS; i++)
        ga->resolved_ink[i] = apply_mono(ga_hw_palette[ga->ink[i] & 0x1F],
                                          ga->monochrome);
}

void ga_init(GateArray *ga) {
    /* Preserve the user's monochrome selection across hard resets: a
     * warm reboot via the overlay shouldn't flip the screen back to
     * colour. ga_set_monochrome() is still the one entrypoint that
     * changes the field. */
    MonoMode keep_mono = ga->monochrome;
    memset(ga, 0, sizeof(*ga));
    ga->monochrome = keep_mono;
    ga->lower_rom = true;
    ga->upper_rom = true;
    ga->screen_mode = 1;
    ga->requested_mode = 1;
    /* Power-on default inks */
    for (int i = 0; i < GA_NUM_INKS; i++)
        ga->ink[i] = 0;
    ga->ink[0]  = 0x1A;   /* typical border */
    ga->ink[1]  = 0x04;
    ga_refresh_palette(ga);
}

void ga_set_monochrome(GateArray *ga, MonoMode m) {
    ga->monochrome = m;
    ga_refresh_palette(ga);
}

void ga_decode_byte(u8 mode, u8 value, u8 out[8]) {
    switch (mode & 0x03) {
        case 0: {
            u8 left = (u8)(((value >> 1) & 1) << 3 |
                           ((value >> 5) & 1) << 2 |
                           ((value >> 3) & 1) << 1 |
                           ((value >> 7) & 1));
            u8 right = (u8)(((value >> 0) & 1) << 3 |
                            ((value >> 4) & 1) << 2 |
                            ((value >> 2) & 1) << 1 |
                            ((value >> 6) & 1));
            for (int i = 0; i < 4; i++) out[i] = left;
            for (int i = 4; i < 8; i++) out[i] = right;
            break;
        }
        case 1:
            for (int pixel = 0; pixel < 4; pixel++) {
                u8 pen = (u8)(((value >> (3 - pixel)) & 1) << 1 |
                              ((value >> (7 - pixel)) & 1));
                out[pixel * 2] = pen;
                out[pixel * 2 + 1] = pen;
            }
            break;
        case 2:
            for (int pixel = 0; pixel < 8; pixel++)
                out[pixel] = (u8)((value >> (7 - pixel)) & 1);
            break;
        case 3: {
            /* Undocumented mode 3 has mode-0 pixel width but only four inks.
             * Bits 7/3 select the left pixel and bits 6/2 the right pixel. */
            u8 left = (u8)(((value >> 3) & 1) << 1 |
                           ((value >> 7) & 1));
            u8 right = (u8)(((value >> 2) & 1) << 1 |
                            ((value >> 6) & 1));
            for (int i = 0; i < 4; i++) out[i] = left;
            for (int i = 4; i < 8; i++) out[i] = right;
            break;
        }
    }
}

/* Longshot, Amstrad CPC CRTC Compendium 1.11 §9.2.2, pp. 50–51.
 * OUT (C),r and OUT (n),A both change the third character.
 * Block OUTs change the fifth. The normal port callback is at
 * 12, 8 or 16 T-states respectively, so it can be on
 * either side of the change. Keep the two RGB values for this scan. */
void ga_begin_ink_write(GateArray *ga, u8 value, int pre_cycles) {
    ga->ink_clocks = 0;
    if (ga->selected_pen >= GA_NUM_INKS) return;
    ga->ink_before = ga->resolved_ink[ga->selected_pen];
    ga->ink_after = apply_mono(ga_hw_palette[value & 31], ga->monochrome);
    if (ga->ink_before != ga->ink_after)
        ga->ink_clocks = pre_cycles == 16 ? 5 : 3;
}

/* Pens are in display order, after soft scroll. NULL denotes the border.
 * The 40010 switches at dot 8 (mode 2 data begins one dot earlier).
 * The 40489 switches at dot 5, even within a low-resolution pixel. */
void ga_render_ink_change(const GateArray *ga, const u8 *pens, u32 *out) {
    int split = ga->plus_timing ? 5 : 8 + (ga->screen_mode == 2);
    for (int i = 0; i < 16; i++) {
        u8 pen = pens ? pens[i] : 16;
        out[i] = pen == ga->selected_pen
            ? (i < split ? ga->ink_before : ga->ink_after)
            : ga->resolved_ink[pen];
    }
}

void ga_write(GateArray *ga, u8 val) {
    u8 func = (val >> 6) & 0x03;
    switch (func) {
        case 0x00:   /* Select pen */
            ga->selected_pen = (val & 0x10) ? 16 : (val & 0x0F);
            break;
        case 0x01:   /* Set ink colour */
            if (ga->selected_pen < GA_NUM_INKS) {
                ga->ink[ga->selected_pen] = val & 0x1F;
                ga->resolved_ink[ga->selected_pen] =
                    apply_mono(ga_hw_palette[val & 0x1F], ga->monochrome);
            }
            break;
        case 0x02:   /* Screen mode + ROM control */
            /* Mode change is latched: real hardware only adopts the new mode
             * at the next HSYNC, so mid-line writes don't tear the current
             * character. Demos with raster mode-splits (and the firmware's
             * mode-set sequence) rely on this to avoid flicker. */
            ga->requested_mode = val & 0x03;
            ga->lower_rom   = !(val & 0x04);
            ga->upper_rom   = !(val & 0x08);
            if (val & 0x10) {
                ga->interrupt_counter = 0;
                ga->interrupt_pending = false;
            }
            break;
        case 0x03:   /* RAM configuration (6128) — handled by CPC top level */
            break;
    }
}

u8 ga_mode(GateArray *ga) {
    return ga->screen_mode;
}

void ga_latch_mode(GateArray *ga) {
    ga->screen_mode = ga->requested_mode;
}

bool ga_hsync(GateArray *ga) {
    bool request = false;
    ga->interrupt_counter++;
    if (ga->interrupt_counter >= 52) {
        ga->interrupt_counter = 0;
        request = true;
    }
    /* VSYNC IRQ resync: 2 HSYNCs after VSYNC begins, if counter >= 32 raise a
     * compensating IRQ, then reset counter. Locks the 300 Hz raster IRQ to
     * VSYNC so the firmware's frame-flyback ticker (INK/BORDER flashing,
     * SOUND queue, etc.) advances at a steady cadence. */
    if (ga->vsync_delay) {
        if (--ga->vsync_delay == 0) {
            if (ga->interrupt_counter >= 32)
                request = true;
            ga->interrupt_counter = 0;
        }
    }
    ga->interrupt_pending |= request;
    return request;
}

void ga_vsync_start(GateArray *ga) {
    ga->vsync_delay = 2;
}

void ga_irq_ack(GateArray *ga) {
    /* On IRQ acknowledge the GA clears bit 5 of the line counter, so a value
     * of ≥32 at ack time drops below the next-IRQ threshold and the firmware
     * gets one IRQ per request instead of two. */
    ga->interrupt_counter &= 0x1F;
}
