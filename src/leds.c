#include "leds.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t dr, dg, db;   /* idle (dark)  colour */
    uint8_t br, bg, bb;   /* active (bright) colour */
} LedPalette;

static const LedPalette palette[LED_COUNT] = {
    [LED_FDC_A]  = { 70, 18, 18,  255,  70,  70 },
    [LED_FDC_B]  = { 70, 18, 18,  255,  70,  70 },
    [LED_IDE]    = { 18, 70, 18,   80, 255,  80 },
    [LED_USB]    = { 25, 50,110,   90, 160, 255 },
    [LED_SD]     = { 25, 50,110,   90, 160, 255 },
    [LED_NET]    = { 80, 70, 18,  255, 224,  32 },   /* Net4CPC — yellow */
    [LED_USIFAC] = { 0 },   /* Split LED renders both halves; entries unused. */
    [LED_M4]     = { 0 },   /* Triple LED renders three segments; entries unused. */
    [LED_PRINTER]= { 70, 50, 18,  255, 200,  90 },   /* warm amber */
    [LED_PICOTRON] = { 0 }, /* Split LED, drawn like LED_USIFAC. */
    [LED_PICOTRON_WIFI] = { 70, 70, 70,  240, 240, 240 },   /* white, like M4 net */
};

/* Idle/active colours for the split-LED halves (USIfAC RS232). The left
 * half is red and signals RX activity; the right half is green and signals
 * TX. Colours chosen to read at a glance against the dark LED bar. */
static const LedPalette palette_usifac_rx = { 70, 18, 18,  255,  70,  70 };
static const LedPalette palette_usifac_tx = { 18, 70, 18,   80, 255,  80 };

/* M4 LED: three segments left-to-right.
 *   power : blue,  steady-on while M4 enabled (no idle state used)
 *   disk  : red,   ping on SD / file API command
 *   net   : white, ping on M4 networking command */
static const LedPalette palette_m4_power = { 25, 50,110,   90, 160, 255 };
static const LedPalette palette_m4_disk  = { 70, 18, 18,  255,  70,  70 };
static const LedPalette palette_m4_net   = { 70, 70, 70,  240, 240, 240 };

static bool   g_enabled  [LED_COUNT];
static Uint64 g_last_ms  [LED_COUNT];   /* Generic, also used for LED_USIFAC RX half */
static Uint64 g_last_ms_b[LED_COUNT];   /* Only used for split LEDs (TX half) */
static bool   g_mouse_inside;
static int    g_mouse_x;
static int    g_mouse_y;
static bool   g_hover_active;
static char   g_hover_label[32];
static float  g_hover_cx;
static float  g_hover_bar_y;

static const char *led_label(LedId id) {
    switch (id) {
    case LED_FDC_A:   return "Disk A";
    case LED_FDC_B:   return "Disk B";
    case LED_IDE:     return "IDE disk";
    case LED_USB:     return "Albireo USB";
    case LED_SD:      return "SD card";
    case LED_NET:     return "Net4CPC";
    case LED_USIFAC:  return "USIfAC";
    case LED_M4:      return "M4";
    case LED_PRINTER: return "Printer";
    case LED_PICOTRON: return "PICOTRON DB9";
    case LED_PICOTRON_WIFI: return "PICOTRON Wi-Fi";
    case LED_COUNT:   break;
    }
    return "";
}

static int led_width(LedId id) {
    const int led_w = 24;
    return id == LED_M4 ? led_w * 3 / 2 : led_w;
}

static void set_hover_label(const char *label, int x, int w, int bar_y) {
    snprintf(g_hover_label, sizeof(g_hover_label), "%s", label);
    g_hover_cx = (float)x + (float)w * 0.5f;
    g_hover_bar_y = (float)bar_y;
    g_hover_active = true;
}

static void update_hover(int x, int y, int w, int h) {
    g_hover_active = false;
    if (!g_mouse_inside)
        return;
    if (g_mouse_x < x || g_mouse_x >= x + w ||
        g_mouse_y < y || g_mouse_y >= y + h)
        return;

    const int led_h = 10;
    const int pad   = 8;

    int n = 0, total_w = 0;
    for (int i = 0; i < LED_COUNT; i++) {
        if (!g_enabled[i]) continue;
        total_w += led_width((LedId)i);
        n++;
    }
    if (n == 0)
        return;
    total_w += (n - 1) * pad;

    int cx = x + (w - total_w) / 2;
    int cy = y + (h - led_h) / 2;
    if (g_mouse_y < cy || g_mouse_y >= cy + led_h)
        return;

    for (int i = 0; i < LED_COUNT; i++) {
        if (!g_enabled[i]) continue;

        int this_w = led_width((LedId)i);
        if (g_mouse_x >= cx && g_mouse_x < cx + this_w) {
            if (i == LED_M4) {
                int seg_w = this_w / 3;
                int seg = (g_mouse_x - cx) / seg_w;
                if (seg < 0) seg = 0;
                if (seg > 2) seg = 2;
                const char *labels[3] = {
                    "M4 power", "M4 disk", "M4 net"
                };
                set_hover_label(labels[seg], cx + seg * seg_w, seg_w, y);
            } else if (i == LED_USIFAC || i == LED_PICOTRON) {
                int half_w = this_w / 2;
                bool tx = (g_mouse_x - cx) >= half_w;
                char label[32];
                snprintf(label, sizeof(label), "%s %s",
                         led_label((LedId)i), tx ? "TX" : "RX");
                set_hover_label(label, cx + (tx ? half_w : 0), half_w, y);
            } else {
                set_hover_label(led_label((LedId)i), cx, this_w, y);
            }
            return;
        }

        cx += this_w + pad;
    }
}

void leds_set_enabled(LedId id, bool enabled) {
    if ((unsigned)id < LED_COUNT) g_enabled[id] = enabled;
}

void leds_ping(LedId id) {
    if ((unsigned)id < LED_COUNT) g_last_ms[id] = SDL_GetTicks();
}

void leds_ping_split(LedId id, bool tx) {
    if ((unsigned)id < LED_COUNT)
        (tx ? g_last_ms_b : g_last_ms)[id] = SDL_GetTicks();
}

void leds_ping_m4_disk(void) { g_last_ms  [LED_M4] = SDL_GetTicks(); }
void leds_ping_m4_net (void) { g_last_ms_b[LED_M4] = SDL_GetTicks(); }

void leds_set_mouse_position(int x, int y, bool inside) {
    g_mouse_x = x;
    g_mouse_y = y;
    g_mouse_inside = inside;
    if (!inside)
        g_hover_active = false;
}

void leds_render(SDL_Renderer *r, int x, int y, int w, int h) {
    /* Bar background */
    SDL_SetRenderDrawColor(r, 18, 18, 18, 255);
    SDL_FRect bg = { (float)x, (float)y, (float)w, (float)h };
    SDL_RenderFillRect(r, &bg);

    /* Top hairline separator */
    SDL_SetRenderDrawColor(r, 50, 50, 50, 255);
    SDL_FRect line = { (float)x, (float)y, (float)w, 1.0f };
    SDL_RenderFillRect(r, &line);

    const int led_w    = 24;
    const int led_w_m4 = led_width(LED_M4); /* M4 is 1.5× wide */
    const int led_h    = 10;
    const int pad      = 8;

    /* Sum widths + padding for centring. LED_M4 contributes the wider
     * footprint; everything else uses led_w. */
    int n = 0, total_w = 0;
    for (int i = 0; i < LED_COUNT; i++) {
        if (!g_enabled[i]) continue;
        total_w += (i == LED_M4) ? led_w_m4 : led_w;
        n++;
    }
    if (n == 0) {
        g_hover_active = false;
        return;
    }
    total_w += (n - 1) * pad;

    int       cx = x + (w - total_w) / 2;
    const int cy = y + (h - led_h) / 2;

    Uint64 now = SDL_GetTicks();
    for (int i = 0; i < LED_COUNT; i++) {
        if (!g_enabled[i]) continue;

        const int this_w = led_width((LedId)i);
        SDL_FRect led = { (float)cx, (float)cy, (float)this_w, (float)led_h };

        if (i == LED_M4) {
            /* Triple-segment LED: blue power (steady), red disk, white net.
             * Three equal slices, single outline around the whole footprint. */
            const int seg_w = led_w_m4 / 3;
            const LedPalette *segs[3] = {
                &palette_m4_power, &palette_m4_disk, &palette_m4_net
            };
            for (int s = 0; s < 3; s++) {
                const LedPalette *p = segs[s];
                bool active;
                if (s == 0) {
                    active = true;                          /* power: always on */
                } else {
                    Uint64 ts = (s == 1) ? g_last_ms[i] : g_last_ms_b[i];
                    active = ts != 0 && (now - ts) < LED_GLOW_MS;
                }
                uint8_t R = active ? p->br : p->dr;
                uint8_t G = active ? p->bg : p->dg;
                uint8_t B = active ? p->bb : p->db;
                SDL_FRect seg = { (float)(cx + s * seg_w), (float)cy,
                                  (float)seg_w, (float)led_h };
                SDL_SetRenderDrawColor(r, R, G, B, 255);
                SDL_RenderFillRect(r, &seg);
            }
            SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
            SDL_RenderRect(r, &led);
        } else if (i == LED_USIFAC || i == LED_PICOTRON) {
            /* Split LED: left half red (RX), right half green (TX). Same
             * outer footprint as a normal LED so the bar layout is
             * unchanged. */
            const int half_w = this_w / 2;
            for (int side = 0; side < 2; side++) {
                const LedPalette *p = side == 0 ? &palette_usifac_rx
                                                : &palette_usifac_tx;
                Uint64 ts = side == 0 ? g_last_ms[i] : g_last_ms_b[i];
                bool active = ts != 0 && (now - ts) < LED_GLOW_MS;
                uint8_t R = active ? p->br : p->dr;
                uint8_t G = active ? p->bg : p->dg;
                uint8_t B = active ? p->bb : p->db;
                SDL_FRect half = { (float)(cx + side * half_w), (float)cy,
                                   (float)half_w, (float)led_h };
                SDL_SetRenderDrawColor(r, R, G, B, 255);
                SDL_RenderFillRect(r, &half);
            }
            /* Single outline around the whole footprint */
            SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
            SDL_RenderRect(r, &led);
        } else {
            const LedPalette *p = &palette[i];
            Uint64 dt = now - g_last_ms[i];
            bool active = g_last_ms[i] != 0 && dt < LED_GLOW_MS;
            uint8_t R = active ? p->br : p->dr;
            uint8_t G = active ? p->bg : p->dg;
            uint8_t B = active ? p->bb : p->db;

            SDL_SetRenderDrawColor(r, R, G, B, 255);
            SDL_RenderFillRect(r, &led);

            /* 1-px dark outline to give the LED a defined edge against the bar */
            SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
            SDL_RenderRect(r, &led);
        }

        cx += this_w + pad;
    }

    update_hover(x, y, w, h);
}

void leds_render_hover(SDL_Renderer *r, int window_w, int window_h) {
    (void)window_h;
    if (!g_hover_active || !g_hover_label[0])
        return;

    const int font_w = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
    const int font_h = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
    int text_w = (int)strlen(g_hover_label) * font_w;
    float box_w = (float)(text_w + 12);
    float box_h = (float)(font_h + 8);
    float box_x = g_hover_cx - box_w * 0.5f;
    float box_y = g_hover_bar_y - box_h - 2.0f;

    if (box_x < 2.0f) box_x = 2.0f;
    if (box_x + box_w > (float)window_w - 2.0f)
        box_x = (float)window_w - box_w - 2.0f;
    if (box_y < 2.0f) box_y = 2.0f;

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 220);
    SDL_FRect bg = { box_x, box_y, box_w, box_h };
    SDL_RenderFillRect(r, &bg);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 230, 230, 230, 255);
    SDL_RenderRect(r, &bg);
    SDL_RenderDebugText(r, box_x + 6.0f, box_y + 4.0f, g_hover_label);
}
