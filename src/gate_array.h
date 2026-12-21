#pragma once
#include "types.h"

/*
 * Amstrad Gate Array (40010 / 40007 / 40008)
 * Controls:
 *   - ink/border colours (16 inks + border, hardware palette)
 *   - screen mode (0=160x200/16c, 1=320x200/4c, 2=640x200/2c)
 *   - ROM enable (lower OS, upper BASIC)
 *   - interrupt timer / raster interrupt counter
 *   - RAM banking (6128 only, via additional latch)
 */

#define GA_NUM_INKS 17   /* 16 inks + 1 border */

/* Monochrome display tint applied to resolved_ink[]. MONO_OFF preserves
 * the original colour palette bit-for-bit. The non-off modes map each
 * CPC ink to a shade of the chosen tint via a Rec. 601 luma transform,
 * emulating a period-typical monochrome monitor (e.g. CPC GT65 green). */
typedef enum {
    MONO_OFF = 0,
    MONO_GREEN,
    MONO_AMBER,
    MONO_WHITE,
} MonoMode;

typedef struct {
    u8  ink[GA_NUM_INKS];    /* hardware colour index (0-31) */
    /* Resolved RGB888 cache of ink[]; kept in sync by ga_init / ga_write so
     * the per-pixel render path can do a single u32 load instead of two
     * dependent array lookups (ink[pen] then ga_hw_palette[idx]). */
    u32 resolved_ink[GA_NUM_INKS];
    /* A port write can change the selected pen inside one character. */
    u32 ink_before, ink_after;
    u8 ink_clocks;           /* character clocks to that change, 0 if idle */
    MonoMode monochrome;     /* tint applied when resolving inks; OFF = colour */
    u8  selected_pen;        /* current pen register (bit 4 = border) */
    u8  screen_mode;         /* 0/1/2 — active mode (latched on HSYNC) */
    u8  requested_mode;      /* mode written via ga_write; copied to screen_mode on next HSYNC */
    bool lower_rom;          /* OS ROM mapped at 0x0000 */
    bool upper_rom;          /* BASIC ROM mapped at 0xC000 */
    u8  interrupt_counter;   /* counts HSYNCs, fires IRQ at 52 */
    u8  vsync_delay;         /* VSYNC→IRQ-resync countdown (2 HSYNCs); 0 = idle */
    bool interrupt_pending;
    bool plus_timing;        /* 40489 ink and interrupt timing */
    bool delayed_hsync;
} GateArray;

/* Hardware palette: 32 entries, RGB888 */
extern const u32 ga_hw_palette[32];

void ga_init(GateArray *ga);
void ga_write(GateArray *ga, u8 val);   /* port 0x7F (A15=0) */
void ga_begin_ink_write(GateArray *ga, u8 value, int pre_cycles);
/* Consume the transition even if the beam is outside the framebuffer. */
static inline bool ga_ink_change_tick(GateArray *ga) {
    return ga->ink_clocks && --ga->ink_clocks == 0;
}
void ga_render_ink_change(const GateArray *ga, const u8 *pens, u32 *out);
void ga_refresh_palette(GateArray *ga);

/* Switch the monochrome tint mode. Re-resolves all 17 inks so the new
 * tint takes effect on the next rendered frame without waiting for the
 * program to rewrite its palette. */
void ga_set_monochrome(GateArray *ga, MonoMode m);
/* Decode one video byte to eight mode-2-resolution pen indices. Lower
 * resolution modes repeat each logical pixel to preserve its hardware width. */
void ga_decode_byte(u8 mode, u8 value, u8 out[8]);
u8   ga_mode(GateArray *ga);
void ga_latch_mode(GateArray *ga);      /* called at the GA's HSYNC cutoff */
bool ga_hsync(GateArray *ga);           /* true if this clock requested an IRQ */
/* ACCC §27.6. Type 3 clocks the legacy GA counter one character after
 * the discrete CRTCs. This extra clock does not apply to DMA or PRI. */
static inline bool ga_hsync_clock(GateArray *ga, bool falling, bool type3) {
    bool delayed = ga->delayed_hsync;
    ga->delayed_hsync = falling && (type3 || ga->plus_timing);
    return delayed || (falling && !ga->delayed_hsync);
}
void ga_vsync_start(GateArray *ga);     /* called on CRTC VSYNC rising edge */
void ga_irq_ack(GateArray *ga);         /* called by Z80 on IRQ acknowledge */
