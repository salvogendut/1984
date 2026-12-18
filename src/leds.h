#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>

/* Drive-activity LED bar rendered below the CPC screen.
 *
 * Categories (color coded):
 *   FDC drives (A, B)      - dark red / bright red
 *   IDE (Symbiface/Cyboard) - dark green / bright green
 *   USB/SD (Albireo, M4)   - dark blue / bright blue
 *
 * Activity is signalled by leds_ping_*() from the device emulation; the LED
 * glows bright for LED_GLOW_MS milliseconds after each ping, then fades to
 * its dark "idle" colour.
 */

#define LED_BAR_H     22
#define LED_GLOW_MS   120

typedef enum {
    LED_FDC_A = 0,
    LED_FDC_B,
    LED_IDE,
    LED_USB,
    LED_SD,
    LED_NET,
    LED_USIFAC,    /* Split red/green: left half = RX, right half = TX. */
    LED_M4,        /* Triple-segment, 1.5× width: blue=power, red=disk, white=net. */
    LED_PRINTER,   /* Centronics parallel printer activity (port 0xEFxx). */
    LED_PICOTRON,  /* Split red/green like LED_USIFAC: DB9 RX, then TX. */
    LED_PICOTRON_WIFI, /* White: PICOTRON Wi-Fi (PerryNet) traffic. */
    LED_COUNT
} LedId;

/* Configure which LEDs to display in the bar. Call after reading config. */
void leds_set_enabled(LedId id, bool enabled);

/* Signal one frame of activity for the given LED. */
void leds_ping(LedId id);

/* Signal one frame of activity for the RX or TX half of a split LED.
 * LED_USIFAC and LED_PICOTRON (its DB9 only) are split. Calling with
 * tx=false lights the red (RX) half; tx=true lights the green (TX) half. */
void leds_ping_split(LedId id, bool tx);

/* M4 board has three segments: power (always lit while enabled), disk,
 * and network. These ping the disk and net segments respectively. */
void leds_ping_m4_disk(void);
void leds_ping_m4_net(void);

/* Track mouse hover over the in-window LED bar. Coordinates are window
 * pixels. Pass inside=false on window leave/capture to clear the tooltip. */
void leds_set_mouse_position(int x, int y, bool inside);

/* Render the LED bar across (x,y,w,h). The caller has already cleared the
 * renderer and drawn the CPC screen above this rect. */
void leds_render(SDL_Renderer *r, int x, int y, int w, int h);

/* Render the active hover label, if any. Call after other bottom UI strips so
 * the tooltip is not covered. */
void leds_render_hover(SDL_Renderer *r, int window_w, int window_h);
