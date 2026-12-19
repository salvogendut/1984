/* 1984 Amstrad CPC emulator
 * Copyright (c) 2026 Salvatore Bognanni
 * Copyright (c) 2026 Nick J. Date
 * Licensed under the GNU General Public License, version 2 (see LICENSE).
 */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <libgen.h>
#include <strings.h>     /* strcasecmp */
#include "config.h"
#include "overlay.h"
#include "notify.h"
#include "host_mount.h"
#include "cpc.h"
#include "mem.h"
#include "paste.h"
#include "kbd_pty.h"
#include "pilot.h"
#include "symbols.h"
#include "screen_text.h"
#include "joy.h"
#include "net4cpc.h"
#include "n4c_stack.h"
#include "tap.h"
#include <unistd.h>
#include "monitor.h"
#include "snapshot.h"
#include "leds.h"
#include "shutter_wav.h"
#include "compat_win.h"   /* net_compat_init() — WSAStartup on Windows */
#include "startup_debug.h"   /* SD_INIT()/SD_LOG() — no-ops unless -DSTARTUP_DEBUG */
#include "gifcap.h"
#include "ffmpeg_gif.h"
#include "webmcap.h"
#include "webgui.h"
#include "websvc.h"
#include "symbos_trace.h"

/* --- Video capture state. F6 -> configurable GIF (built-in, with an
 * optional FFmpeg optimization pass); the overlay picker records WebM. */
static GifCap  *g_videocap_gif  = NULL;
static WebmCap *g_videocap_webm = NULL;
static uint64_t g_videocap_gif_interval_ns = 0;
static uint64_t g_videocap_gif_elapsed_ns = 0;
static bool     g_videocap_gif_first = false;
static bool     g_videocap_gif_optimize = false;
static char    *g_videocap_gif_path = NULL;
static FILE    *g_audiocap_wav  = NULL;
static uint32_t g_audiocap_bytes = 0;

bool videocap_active(void) {
    return g_videocap_gif != NULL || g_videocap_webm != NULL;
}
int videocap_frame_count(void) {
    if (g_videocap_gif)  return gifcap_frame_count(g_videocap_gif);
    if (g_videocap_webm) return webmcap_frame_count(g_videocap_webm);
    return 0;
}

static bool path_ends_with(const char *p, const char *suffix) {
    size_t lp = strlen(p), ls = strlen(suffix);
    if (lp < ls) return false;
    return strcasecmp(p + lp - ls, suffix) == 0;
}

static bool gif_width_supported(int width) {
    return width == 768 || width == 576 || width == 384 ||
           width == 256 || width == 192;
}

static bool gif_fps_supported(int fps) {
    return fps == 25 || fps == 20 || fps == 10 || fps == 5;
}

bool videocap_start(const char *path, int gif_width, int gif_fps,
                    bool gif_ffmpeg) {
    if (!path || !path[0]) return false;
    if (videocap_active()) return true;
    if (path_ends_with(path, ".webm")) {
        g_videocap_webm = webmcap_open(path,
                                       CPC_SCREEN_W, CPC_SCREEN_H,
                                       CPC_SCREEN_W, WINDOW_H);
        if (!g_videocap_webm) {
            fprintf(stderr, "[videocap] WebM start failed for '%s'\n", path);
            return false;
        }
    } else {
        if (!gif_width_supported(gif_width))
            gif_width = GIF_CAPTURE_WIDTH_DEFAULT;
        if (!gif_fps_supported(gif_fps))
            gif_fps = GIF_CAPTURE_FPS_DEFAULT;
        int gif_height = (gif_width * 3) / 4;

        int delay_cs = 100 / gif_fps;
        g_videocap_gif = gifcap_open(path,
                                     CPC_SCREEN_W, CPC_SCREEN_H,
                                     gif_width, gif_height,
                                     delay_cs);
        if (!g_videocap_gif) {
            fprintf(stderr, "[videocap] GIF open failed for '%s'\n", path);
            return false;
        }

        g_videocap_gif_optimize = gif_ffmpeg && FFMPEG_GIF_SUPPORTED;
        if (g_videocap_gif_optimize) {
            size_t path_len = strlen(path) + 1;
            g_videocap_gif_path = malloc(path_len);
            if (g_videocap_gif_path)
                memcpy(g_videocap_gif_path, path, path_len);
            else
                g_videocap_gif_optimize = false;
        }
        g_videocap_gif_interval_ns = 1000000000ULL / (uint64_t)gif_fps;
        g_videocap_gif_elapsed_ns = 0;
        g_videocap_gif_first = true;
    }
    fprintf(stderr, "[videocap] recording to %s\n", path);
    return true;
}
void videocap_stop(void) {
    if (g_videocap_gif) {
        int n = gifcap_frame_count(g_videocap_gif);
        gifcap_close(g_videocap_gif);
        g_videocap_gif = NULL;
        fprintf(stderr, "[videocap] GIF stopped (%d frames)\n", n);
        if (g_videocap_gif_optimize && g_videocap_gif_path)
            ffmpeg_gif_optimize(g_videocap_gif_path);
    }
    free(g_videocap_gif_path);
    g_videocap_gif_path = NULL;
    g_videocap_gif_optimize = false;
    if (g_videocap_webm) {
        webmcap_close(g_videocap_webm);
        g_videocap_webm = NULL;
    }
}

static bool videocap_gif_due(uint64_t emulated_frame_ns) {
    if (g_videocap_gif_first) {
        g_videocap_gif_first = false;
        return true;
    }
    g_videocap_gif_elapsed_ns += emulated_frame_ns;
    if (g_videocap_gif_elapsed_ns < g_videocap_gif_interval_ns)
        return false;
    g_videocap_gif_elapsed_ns %= g_videocap_gif_interval_ns;
    return true;
}

static void wav_u16(FILE *f, uint16_t v) {
    fputc((int)(v & 0xFF), f);
    fputc((int)((v >> 8) & 0xFF), f);
}

static void wav_u32(FILE *f, uint32_t v) {
    fputc((int)(v & 0xFF), f);
    fputc((int)((v >> 8) & 0xFF), f);
    fputc((int)((v >> 16) & 0xFF), f);
    fputc((int)((v >> 24) & 0xFF), f);
}

static void wav_header(FILE *f, int sample_rate, uint32_t data_bytes) {
    uint32_t byte_rate = (uint32_t)sample_rate * 2u * 16u / 8u;
    fwrite("RIFF", 1, 4, f);
    wav_u32(f, 36u + data_bytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    wav_u32(f, 16);
    wav_u16(f, 1);                     /* PCM */
    wav_u16(f, 2);                     /* stereo */
    wav_u32(f, (uint32_t)sample_rate);
    wav_u32(f, byte_rate);
    wav_u16(f, 2u * 16u / 8u);         /* block align */
    wav_u16(f, 16);                    /* bits per sample */
    fwrite("data", 1, 4, f);
    wav_u32(f, data_bytes);
}

bool audiocap_start(const char *path) {
    if (!path || !path[0]) return false;
    if (g_audiocap_wav) return true;
    g_audiocap_wav = fopen(path, "wb");
    if (!g_audiocap_wav) {
        fprintf(stderr, "[audiocap] WAV open failed for '%s'\n", path);
        return false;
    }
    g_audiocap_bytes = 0;
    wav_header(g_audiocap_wav, CPC_AUDIO_SAMPLE_RATE, 0);
    fprintf(stderr, "[audiocap] recording 44100 Hz stereo s16 -> %s\n", path);
    return true;
}

bool audiocap_active(void) {
    return g_audiocap_wav != NULL;
}

void audiocap_write(const s16 *samples, int frames, int sample_rate) {
    if (!g_audiocap_wav || !samples || frames <= 0) return;
    if (sample_rate != CPC_AUDIO_SAMPLE_RATE) return;
    for (int i = 0; i < frames * 2; i++)
        wav_u16(g_audiocap_wav, (uint16_t)samples[i]);
    g_audiocap_bytes += (uint32_t)frames * 2u * 2u;
}

void audiocap_stop(void) {
    if (!g_audiocap_wav) return;
    fseek(g_audiocap_wav, 0, SEEK_SET);
    wav_header(g_audiocap_wav, CPC_AUDIO_SAMPLE_RATE, g_audiocap_bytes);
    fclose(g_audiocap_wav);
    g_audiocap_wav = NULL;
    fprintf(stderr, "[audiocap] WAV stopped (%u bytes PCM)\n", g_audiocap_bytes);
}

/* Synchronise the Net4CPC TAP backend with the current config. Used at
 * boot and after the overlay flips net4cpc / net4cpc_tap. cli_tap_dev
 * is the --tap=NAME the user passed on the command line (NULL/empty if
 * none); it suppresses auto-setup so power users keep full control.
 *
 * Persistence model: the auto-tap device ('cpc-tap0' on Linux, 'tap0'
 * on BSDs — the BSD tap driver only accepts 'tap<N>' names) lives for
 * the host uptime — created once on first enable (one elevation
 * prompt), reused across subsequent 1984 launches in the same session
 * (zero prompts), cleared by the kernel on reboot. On overlay-toggle-off
 * we just detach our fd from it; the device itself stays, so flipping
 * the toggle back on also doesn't prompt. */
static void net4cpc_tap_sync(Config *cfg, const char *cli_tap_dev) {
#if !TAP_SUPPORTED
    /* No L2 TAP on this OS — the overlay hides the toggle, the config
     * field stays a no-op, and Net4CPC stays on the host-socket
     * fallback unconditionally. Silently return. */
    (void)cfg; (void)cli_tap_dev;
    return;
#else
    const bool want_auto =
        cfg->net4cpc && cfg->net4cpc_tap &&
        (!cli_tap_dev || !cli_tap_dev[0]);
    const bool want_cli =
        cli_tap_dev && cli_tap_dev[0] && cfg->net4cpc;

    /* Idempotent: if the currently-active backend already matches what
     * cfg asks for, do nothing. Cold-boot saves on unrelated fields
     * re-enter this path; tearing down and re-creating the tap every
     * time would re-prompt for pkexec on every overlay save. */
    static bool have_auto = false;
    static char have_cli_name[64] = "";
    if (want_auto && have_auto) return;
    if (want_cli && strncmp(have_cli_name, cli_tap_dev, sizeof(have_cli_name)) == 0)
        return;
    if (!want_auto && !want_cli && !have_auto && !have_cli_name[0])
        return;

    /* Detach from any previously-attached tap. We deliberately do NOT
     * delete the kernel device — leaving it lets the next enable
     * (this run or a future launch) attach without re-prompting. */
    if (have_auto) {
        net4cpc_attach_tap(NULL);
        n4c_stack_set_dhcp_enabled(false);
        n4c_stack_set_dns_enabled(false);
        have_auto = false;
    }
    if (have_cli_name[0]) {
        net4cpc_attach_tap(NULL);
        have_cli_name[0] = '\0';
    }

    if (want_cli) {
        if (net4cpc_attach_tap(cli_tap_dev) < 0) {
            fprintf(stderr, "1984: TAP attach failed, "
                    "Net4CPC will use the legacy host-socket fallback.\n");
            return;
        }
        snprintf(have_cli_name, sizeof(have_cli_name), "%s", cli_tap_dev);
        return;
    }

    if (!want_auto) return;

    /* Linux's ip(8) accepts any device name; we use 'cpc-tap0' so the
     * device is visibly attributable. BSD if_tap drivers (FreeBSD,
     * NetBSD, OpenBSD) only accept names of the form 'tap<digits>'
     * because the name is used to select the clone driver; pick a
     * portable 'tap0' there. */
#if defined(__linux__)
    static const char auto_name[] = "cpc-tap0";
#else
    static const char auto_name[] = "tap0";
#endif
    /* Build "host_ip/cidr" from host_ip and netmask dotted-quads.
     * Count contiguous set bits to get the prefix length. */
    unsigned a, b, c, d;
    int cidr = 24;
    if (sscanf(cfg->net4cpc_tap_netmask, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        u32 mask = (a << 24) | (b << 16) | (c << 8) | d;
        cidr = 0; while (mask & 0x80000000u) { cidr++; mask <<= 1; }
    }
    char host_cidr[40];
    snprintf(host_cidr, sizeof(host_cidr), "%s/%d",
             cfg->net4cpc_tap_host_ip, cidr);
    if (tap_auto_create(auto_name, host_cidr) < 0) {
        fprintf(stderr, "1984: auto TAP setup failed; Net4CPC stays on "
                "the legacy host-socket fallback.\n");
        return;
    }
    if (net4cpc_attach_tap(auto_name) < 0) {
        fprintf(stderr, "1984: TAP attach failed after auto-create.\n");
        return;
    }
    n4c_stack_set_dhcp_params(cfg->net4cpc_tap_host_ip,
                              cfg->net4cpc_tap_netmask,
                              cfg->net4cpc_tap_lease_start,
                              cfg->net4cpc_tap_lease_end);
    n4c_stack_set_dhcp_enabled(true);
    n4c_stack_set_dns_enabled(true);
    have_auto = true;
#endif /* TAP_SUPPORTED */
}

static void apply_led_enables(const Config *cfg) {
    /* Floppies: shown when an FDC is wired (664/6128 built-in; 464 needs DDI-1). */
    bool fdc_present = !cpc_model_is_console(cfg->model) &&
        (cpc_model_has_builtin_fdc(cfg->model) || cfg->dd1);
    leds_set_enabled(LED_FDC_A, fdc_present);
    leds_set_enabled(LED_FDC_B, fdc_present);
    /* MX4-bus cards light when the expansion bus is connected — they carry
     * their own onboard ROM and no longer depend on the generic ROM Board. */
    bool mx4 = cfg->mx4;
    leds_set_enabled(LED_IDE, mx4 && cfg->symbiface_ide);
    leds_set_enabled(LED_USB, mx4 && cfg->albireo);
    leds_set_enabled(LED_SD,  false);            /* retired — replaced by LED_M4 */
    leds_set_enabled(LED_M4,  mx4 && cfg->m4);
    leds_set_enabled(LED_NET, mx4 && cfg->net4cpc);
    leds_set_enabled(LED_USIFAC, mx4 && cfg->usifac);
    leds_set_enabled(LED_PICOTRON, mx4 && cfg->picotron);
    leds_set_enabled(LED_PICOTRON_WIFI, mx4 && cfg->picotron);
    /* Printer is gated on the MX4 expansion bus (parallel port wired
     * through the MX4 connector in this emulator). */
    leds_set_enabled(LED_PRINTER, mx4);
}

/* OS title is just "1984" now; the model name and F-key hints render
 * inside the SDL window in the top-left header drawn each frame. */
#define TITLE_NORMAL_464  "1984"
#define TITLE_NORMAL_664  "1984"
#define TITLE_NORMAL_6128 "1984"
#define TITLE_CAPTURED    "Mouse captured  |  Ctrl+Enter to release"

static const char *title_for_model(CpcModel m) {
    switch (m) {
        case MODEL_464:  return TITLE_NORMAL_464;
        case MODEL_664:  return TITLE_NORMAL_664;
        default:         return TITLE_NORMAL_6128;
    }
}

static void set_mouse_capture(SDL_Window *win, bool capture, bool *flag, CpcModel model) {
    SDL_SetWindowRelativeMouseMode(win, capture);
    *flag = capture;
    SDL_SetWindowTitle(win, capture ? TITLE_CAPTURED : title_for_model(model));
}

static void usage(const char *prog, int code) {
    FILE *out = code ? stderr : stdout;
    fprintf(out,
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  --464               Boot as CPC 464 (overrides config)\n"
        "  --664               Boot as CPC 664 (overrides config)\n"
        "  --6128              Boot as CPC 6128 (overrides config)\n"
        "  --464plus           Boot as CPC 464 Plus (overrides config)\n"
        "  --6128plus          Boot as CPC 6128 Plus (overrides config)\n"
        "  --gx4000            Boot as Amstrad GX4000 (overrides config)\n"
        "  --crtc=TYPE         CRTC type: auto, type0, type1, type2 or type3\n"
        "  --dd1               Enable DDI-1 floppy interface on CPC 464 (overrides config)\n"
        "  --memory=KB         RAM size: 64, 128, 256, 512 or 576 (overrides config)\n"
        "  --config=PATH       Use PATH as the config file instead of ~/.config/1984/1984.conf\n"
        "                      (read-only; config_save still targets the default path)\n"
        "  --disk-a=PATH       Mount a DSK image in drive A (overrides config)\n"
        "  --disk-b=PATH       Mount a DSK image in drive B (overrides config)\n"
        "  --sdl-fm            Force the built-in SDL disk-image browser\n"
        "  --rom-os=PATH       Replace the OS (lower) ROM image\n"
        "  --cartridge=PATH    Load a CPC Plus RIFF CPR cartridge\n"
        "  --rom-slot=N:PATH   Load a ROM image into upper ROM slot N (0-31)\n"
        "                      May be specified multiple times\n"
        "  --trace-io          Log CRTC/Gate Array register writes to stderr\n"
        "  --trace-palette     Log palette writes and the firmware-flush fallback to stderr\n"
        "  --trace-input       Log keyboard and joystick events to stderr (row 9 scans, gamepad/joystick events, key up/down)\n"
        "  --trace-v9990       Log PowerGraph display-mode and output changes to stderr\n"
        "  --trace-m4          Log every M4 board command and response to stderr\n"
        "  --trace-symbos-msg  Log SymbOS RST #10 message sends (net-daemon range) to stderr\n"
        "  --trace-albireo     Log every Albireo (CH376) command and response to stderr\n"
        "  --trace-net4cpc     Log every Net4CPC (W5100S) register access and socket command to stderr\n"
        "  --trace-tap         Log TAP-backed network stack events (ARP, IP, UDP, ICMP, TCP) to stderr\n"
        "  --autostart=NAME    After boot, types run\"NAME into BASIC\n"
        "  --paste=TEXT        After boot, types TEXT verbatim (\\n becomes Enter)\n"
        "  --load-sna=PATH     Load an Amstrad .sna snapshot file after init (.sna v1-v3)\n"
        "  --tap=DEVNAME       Bind Net4CPC to a Linux TAP device for real LAN access.\n"
        "                      Pass --tap= (empty) to let the kernel auto-name (tap0…).\n"
        "                      Needs CAP_NET_ADMIN or a pre-created persistent TAP.\n"
        "  --save-sna-at=N:PATH  Save a .sna snapshot at frame N (typically pairs with --paste / --autostart)\n"
        "  --save-sna-at-ide=N:PATH  Save a .sna snapshot when the Nth ATA command is issued (for cross-emulator bisection)\n"
        "  --screenshot-at=N:PATH  Save a screenshot at frame N to PATH, then exit\n"
        "  --joy-script=SPEC   Scripted joystick (row 9). SPEC = comma-separated DIRS:FRAMES\n"
        "                      steps; DIRS = u d l r 1 2 (Fire1/2) or - (neutral).\n"
        "                      e.g. --joy-script=d:150,-:30,u:150 (down, rest, up)\n"
        "  --key-script=SPEC   Scripted CPC keys; works with --load-sna. SPEC =\n"
        "                      comma-separated KEYS:FRAMES steps; KEYS = CPC key\n"
        "                      names joined with + (A-Z 0-9 F0-F9 SPACE RETURN ESC\n"
        "                      SHIFT CTRL COPY DEL UP DOWN LEFT RIGHT ..., see\n"
        "                      src/kbd.h) or - (none). Only named keys are driven.\n"
        "                      e.g. --key-script=-:100,G:3,-:50,SHIFT+2:3\n"
        "  --no-throttle       Run as fast as the host allows instead of in real\n"
        "                      time (for headless batch runs; the emulated timing\n"
        "                      is unchanged, live audio is discarded)\n"
        "  --gif-out=PATH      Record a GIF from boot using the configured capture profile\n"
        "                      (finalised on exit; pairs with --exit-after)\n"
        "  --audio-out=PATH    Record emulator audio to a WAV file from boot\n"
        "  --exit-after=N      Quit after frame N (deterministic headless capture)\n"
        "  --printer-pdf=DIR   Capture parallel-printer output to timestamped PDFs in DIR\n"
        "  --printer-real      Spool captured pages to the host's default CUPS printer (lp)\n"
        "  --symbols=PATH      Load an SDCC .map file and annotate the disassembler/monitor\n"
        "                      output with the closest preceding symbol. Repeatable.\n"
        "                      Use --symbols=HEX:PATH to apply the map only when the live\n"
        "                      RAM bank (GA MMR) equals HEX, useful for paged OSes like FUZIX.\n"
        "  --monitor-pty       Open a PTY for the memory monitor (minicom -b 9600 -D <path>)\n"
        "  --kbd-pty           Open a PTY that injects writes as keystrokes and streams\n"
        "                      the firmware text-out (&BB5A) for external test harnesses\n"
        "  --ocr-monitor       Adds an in-memory screen-text reader: each frame we scan\n"
        "                      video RAM, decode against the firmware font, and stream the\n"
        "                      80x25 (or 40x25) char grid out the kbd PTY on change. Lets\n"
        "                      probes follow CP/M+ output that bypasses &BB5A. Implies\n"
        "                      --kbd-pty.\n"
        "  --pilot[=ARG]       Open a PTY that auto-pilots the mouse pointer (or CPC\n"
        "                      joystick) from host-sent polar commands. ARG = a symlink\n"
        "                      path for a stable alias, or 'mouse'/'joystick' to pick the\n"
        "                      initial target. Send 'R THETA' lines (R=speed, THETA=deg,\n"
        "                      0=right/90=up); 'press N'/'click N'; 'target mouse|joy'.\n"
        "  --pilot-replies-stderr Mirror machine-readable pilot replies to stderr.\n"
        "  --web[=PORT]        Serve the emulator to a browser: live screen plus\n"
        "                      keyboard/joystick/paste/reset controls over HTTP\n"
        "                      (default port 1984). Implies --headless: no window\n"
        "                      on the host, the browser is the only interface.\n"
        "                      (The overlay toggle / web_gui config key start the\n"
        "                      same server with the host window still visible.)\n"
        "                      Binds 0.0.0.0 — anyone on the network can view and\n"
        "                      type; no authentication.\n"
        "  --headless          No window on the host: render off-screen and use\n"
        "                      the dummy audio driver (implied by --web).\n"
        "  -h, --help          Show this help and exit\n"
        "\n"
        "Keyboard shortcuts:\n"
        "  F4     Save screenshot (.ppm)\n"
        "  F5     Warm reset\n"
        "  F6     Toggle video capture (.gif in CWD)\n"
        "  F8     Open/close memory monitor / disassembler\n"
        "  F9     Options overlay\n"
        "  F11    Toggle fullscreen\n"
        "  F12    Quit\n"
        "  Ctrl+V Paste clipboard text into the emulator\n"
        "\n"
        "Configuration file: ~/.config/1984/1984.conf\n",
        prog);
    exit(code);
}

typedef enum {
    AUTOSTART_NONE = 0,
    AUTOSTART_CLI,
    AUTOSTART_PASTE,
    AUTOSTART_DISK_SESSION
} AutostartSource;

static int autostart_delay_frames(void) {
    int delay = 42;
    const char *e = getenv("ONE_K_AUTOSTART_FRAMES");
    if (e) {
        int requested = atoi(e);
        if (requested > 0)
            delay = requested;
    }
    return delay;
}

static bool arm_disk_session_autostart(const Overlay *overlay,
                                       const CPC *cpc,
                                       AutostartSource *source,
                                       int *countdown) {
    int drive;
    if (!overlay_disk_autostart_get(overlay, &drive, NULL, NULL) ||
        !cpc_model_has_keyboard(cpc->model) || drive < 0 || drive > 1 ||
        !cpc->drive[drive].inserted)
        return false;
    *source = AUTOSTART_DISK_SESSION;
    *countdown = autostart_delay_frames();
    return true;
}

int main(int argc, char *argv[]) {

    SD_INIT();
    SD_LOG("main() entered, argc=%d", argc);
    net_compat_init();   /* initialise Winsock (no-op on POSIX) */
    SD_LOG("net_compat_init done");

    const char *config_path     = NULL;   /* --config=PATH overrides ~/.config/1984/1984.conf */
    const char *autostart       = NULL;
    const char *paste_arg       = NULL;
    const char *load_sna_arg    = NULL;
    const char *tap_dev_arg     = NULL;   /* --tap=DEVNAME for Net4CPC backend */
    const char *disk_a_arg      = NULL;
    const char *disk_b_arg      = NULL;
    bool        sdl_fm          = false;  /* force built-in Media disk browser */
    const char *rom_os_arg      = NULL;
    const char *cartridge_arg   = NULL;
    int         screenshot_frame = -1;
    const char *screenshot_path  = NULL;
    int         save_sna_frame   = -1;
    const char *save_sna_path    = NULL;
    int         save_sna_ide_cmd = -1;
    const char *save_sna_ide_path = NULL;
    const char *joyscript_arg    = NULL;  /* --joy-script=SPEC: scripted joystick */
    const char *keyscript_arg    = NULL;  /* --key-script=SPEC: scripted keys */
    bool        no_throttle      = false; /* --no-throttle: run flat out */
    const char *gifout_arg       = NULL;  /* --gif-out=PATH: record a GIF from boot */
    const char *audioout_arg     = NULL;  /* --audio-out=PATH: record WAV audio from boot */
    int         exit_after       = -1;    /* --exit-after=N: quit at frame N */
    const char *printer_pdf_dir_arg = NULL; /* --printer-pdf=DIR */
    bool        printer_real_arg = false;   /* --printer-real */
    bool        trace_io         = false;
    bool        trace_v9990      = false;
    bool        monitor_pty      = false;
    bool        web_cli          = false;   /* --web[=PORT] */
    int         web_cli_port     = 0;       /* 0 = use config value */
    bool        headless         = false;   /* --headless: offscreen video */
    bool        kbd_pty_enabled  = false;
    bool        ocr_monitor_enabled = false;
    bool        pilot_enabled    = false;       /* --pilot */
    const char *pilot_link       = NULL;        /* --pilot=LINK (symlink alias) */
    PilotTarget pilot_target0    = PILOT_MOUSE;  /* --pilot=mouse|joystick */
    bool        pilot_reply_stderr = false;    /* --pilot-replies-stderr */
    CpcModel    model_override   = (CpcModel)-1;  /* -1 = no override */
    CrtcType    crtc_override    = CRTC_TYPE_AUTO;
    bool        crtc_override_set = false;
    bool        dd1_override     = false;
    int         memory_override  = 0;             /* 0 = no override */

    /* --rom-slot=N:PATH pairs collected from CLI */
    struct { int slot; const char *path; } rom_slots[ROM_EXT_COUNT];
    int rom_slot_count = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
            usage(argv[0], 0);
        else if (strncmp(argv[i], "--config=", 9) == 0 && argv[i][9] != '\0')
            config_path = argv[i] + 9;
        else if (strncmp(argv[i], "--autostart=", 12) == 0 && argv[i][12] != '\0')
            autostart = argv[i] + 12;
        else if (strncmp(argv[i], "--paste=", 8) == 0 && argv[i][8] != '\0')
            paste_arg = argv[i] + 8;
        else if (strncmp(argv[i], "--load-sna=", 11) == 0 && argv[i][11] != '\0')
            load_sna_arg = argv[i] + 11;
        else if (strncmp(argv[i], "--tap=", 6) == 0)
            tap_dev_arg = argv[i] + 6;   /* may be empty: kernel auto-names */
        else if (strncmp(argv[i], "--disk-a=", 9) == 0 && argv[i][9] != '\0')
            disk_a_arg = argv[i] + 9;
        else if (strncmp(argv[i], "--disk-b=", 9) == 0 && argv[i][9] != '\0')
            disk_b_arg = argv[i] + 9;
        else if (strcmp(argv[i], "--sdl-fm") == 0)
            sdl_fm = true;
        else if (strncmp(argv[i], "--rom-os=", 9) == 0 && argv[i][9] != '\0')
            rom_os_arg = argv[i] + 9;
        else if (strncmp(argv[i], "--cartridge=", 12) == 0 && argv[i][12] != '\0')
            cartridge_arg = argv[i] + 12;
        else if (strncmp(argv[i], "--rom-slot=", 11) == 0 && argv[i][11] != '\0') {
            const char *arg = argv[i] + 11;
            char *colon = strchr(arg, ':');
            if (!colon || colon == arg || colon[1] == '\0') {
                fprintf(stderr, "%s: --rom-slot requires N:PATH format\n", argv[0]);
                usage(argv[0], 1);
            }
            int slot = atoi(arg);
            if (slot < 0 || slot >= ROM_EXT_COUNT) {
                fprintf(stderr, "%s: --rom-slot slot number must be 0-%d\n",
                        argv[0], ROM_EXT_COUNT - 1);
                usage(argv[0], 1);
            }
            if (rom_slot_count < ROM_EXT_COUNT) {
                rom_slots[rom_slot_count].slot = slot;
                rom_slots[rom_slot_count].path = colon + 1;
                rom_slot_count++;
            }
        } else if (strcmp(argv[i], "--464") == 0) {
            model_override = MODEL_464;
        } else if (strcmp(argv[i], "--664") == 0) {
            model_override = MODEL_664;
        } else if (strcmp(argv[i], "--6128") == 0) {
            model_override = MODEL_6128;
        } else if (strcmp(argv[i], "--464plus") == 0) {
            model_override = MODEL_464_PLUS;
        } else if (strcmp(argv[i], "--6128plus") == 0) {
            model_override = MODEL_6128_PLUS;
        } else if (strcmp(argv[i], "--gx4000") == 0) {
            model_override = MODEL_GX4000;
        } else if (strncmp(argv[i], "--crtc=", 7) == 0 && argv[i][7] != '\0') {
            if (!config_parse_crtc_type(argv[i] + 7, &crtc_override)) {
                fprintf(stderr,
                        "%s: --crtc must be auto, type0, type1, type2 or type3\n",
                        argv[0]);
                return 2;
            }
            crtc_override_set = true;
        } else if (strcmp(argv[i], "--dd1") == 0) {
            dd1_override = true;
        } else if (strncmp(argv[i], "--memory=", 9) == 0 && argv[i][9] != '\0') {
            int kb = atoi(argv[i] + 9);
            if (kb != 64 && kb != 128 && kb != 256 && kb != 512 && kb != 576) {
                fprintf(stderr, "%s: --memory=KB must be 64, 128, 256, 512 or 576\n", argv[0]);
                return 2;
            }
            memory_override = kb;
        } else if (strncmp(argv[i], "--symbols=", 10) == 0 && argv[i][10] != '\0') {
            /* Two forms:
             *   --symbols=PATH               (matches any MMR)
             *   --symbols=HEX:PATH           (only when ram_bank == HEX)
             * Repeatable. */
            const char *arg = argv[i] + 10;
            const char *colon = strchr(arg, ':');
            int mmr = SYMBOLS_ANY_MMR;
            const char *path = arg;
            if (colon) {
                /* Try parsing the prefix as a hex byte. If it fails (e.g.
                 * a Windows path like C:\), fall back to "any MMR". */
                char *endp = NULL;
                long v = strtol(arg, &endp, 16);
                if (endp == colon && v >= 0 && v <= 0xFF) {
                    mmr  = (int)v;
                    path = colon + 1;
                }
            }
            symbols_load(path, mmr);
        } else if (strcmp(argv[i], "--monitor-pty") == 0) {
            monitor_pty = true;
        } else if (strcmp(argv[i], "--web") == 0) {
            web_cli = true;
        } else if (strncmp(argv[i], "--web=", 6) == 0 && argv[i][6] != '\0') {
            web_cli = true;
            web_cli_port = atoi(argv[i] + 6);
            if (web_cli_port < 1 || web_cli_port > 65535) {
                fprintf(stderr, "%s: --web=PORT must be 1..65535\n", argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--kbd-pty") == 0) {
            kbd_pty_enabled = true;
        } else if (strcmp(argv[i], "--pilot") == 0) {
            pilot_enabled = true;
        } else if (strncmp(argv[i], "--pilot=", 8) == 0) {
            pilot_enabled = true;
            const char *a = argv[i] + 8;
            if (!strcmp(a, "mouse"))                         pilot_target0 = PILOT_MOUSE;
            else if (!strcmp(a, "joystick") || !strcmp(a, "joy")) pilot_target0 = PILOT_JOY;
            else if (a[0])                                    pilot_link = a;  /* symlink path */
        } else if (strcmp(argv[i], "--pilot-replies-stderr") == 0) {
            pilot_reply_stderr = true;
        } else if (strcmp(argv[i], "--ocr-monitor") == 0) {
            kbd_pty_enabled = true;   /* OCR output piggybacks on the kbd PTY */
            ocr_monitor_enabled = true;
        } else if (strcmp(argv[i], "--trace-io") == 0) {
            trace_io = true;
        } else if (strcmp(argv[i], "--trace-palette") == 0) {
            cpc_trace_palette = 1;
        } else if (strcmp(argv[i], "--trace-input") == 0) {
            cpc_trace_input = 1;
        } else if (strcmp(argv[i], "--trace-v9990") == 0) {
            trace_v9990 = true;
        } else if (strcmp(argv[i], "--trace-m4") == 0) {
            m4_trace = 1;
        } else if (strcmp(argv[i], "--trace-symbos-msg") == 0) {
            symbos_trace_enable();
        } else if (strcmp(argv[i], "--trace-albireo") == 0) {
            ch376_trace = 1;
        } else if (strcmp(argv[i], "--trace-net4cpc") == 0) {
            net4cpc_trace = 1;
        } else if (strcmp(argv[i], "--trace-tap") == 0) {
            n4c_stack_trace = 1;
        } else if (strncmp(argv[i], "--screenshot-at=", 16) == 0 && argv[i][16] != '\0') {
            const char *arg = argv[i] + 16;
            char *colon = strchr(arg, ':');
            if (!colon || colon == arg || colon[1] == '\0') {
                fprintf(stderr, "%s: --screenshot-at requires N:PATH format\n", argv[0]);
                usage(argv[0], 1);
            }
            screenshot_frame = atoi(arg);
            screenshot_path  = colon + 1;
        } else if (strncmp(argv[i], "--joy-script=", 13) == 0 && argv[i][13] != '\0') {
            joyscript_arg = argv[i] + 13;
        } else if (strncmp(argv[i], "--key-script=", 13) == 0 && argv[i][13] != '\0') {
            keyscript_arg = argv[i] + 13;
        } else if (strcmp(argv[i], "--no-throttle") == 0) {
            no_throttle = true;
        } else if (strncmp(argv[i], "--gif-out=", 10) == 0 && argv[i][10] != '\0') {
            gifout_arg = argv[i] + 10;
        } else if (strncmp(argv[i], "--audio-out=", 12) == 0 && argv[i][12] != '\0') {
            audioout_arg = argv[i] + 12;
        } else if (strncmp(argv[i], "--printer-pdf=", 14) == 0 && argv[i][14] != '\0') {
            printer_pdf_dir_arg = argv[i] + 14;
        } else if (strcmp(argv[i], "--printer-real") == 0) {
            printer_real_arg = true;
        } else if (strncmp(argv[i], "--exit-after=", 13) == 0 && argv[i][13] != '\0') {
            exit_after = atoi(argv[i] + 13);
        } else if (strncmp(argv[i], "--save-sna-at=", 14) == 0 && argv[i][14] != '\0') {
            const char *arg = argv[i] + 14;
            char *colon = strchr(arg, ':');
            if (!colon || colon == arg || colon[1] == '\0') {
                fprintf(stderr, "%s: --save-sna-at requires N:PATH format\n", argv[0]);
                usage(argv[0], 1);
            }
            save_sna_frame = atoi(arg);
            save_sna_path  = colon + 1;
        } else if (strncmp(argv[i], "--save-sna-at-ide=", 18) == 0 && argv[i][18] != '\0') {
            const char *arg = argv[i] + 18;
            char *colon = strchr(arg, ':');
            if (!colon || colon == arg || colon[1] == '\0') {
                fprintf(stderr, "%s: --save-sna-at-ide requires N:PATH format\n", argv[0]);
                usage(argv[0], 1);
            }
            save_sna_ide_cmd = atoi(arg);
            save_sna_ide_path = colon + 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "%s: unrecognised option '%s'\n", argv[0], argv[i]);
            usage(argv[0], 1);
        }
    }

    /* --web is "emulator as a service": a self-contained multi-session
     * daemon, not just a headless flavor of the classic single-CPC loop.
     * Dispatch here before config_load_from() ever touches the host
     * user's real config — every session boots from clean defaults
     * instead (see websvc.c's session_create()). */
    if (web_cli) {
        SD_LOG("--web: dispatching to websvc_run");
        return websvc_run(web_cli_port ? web_cli_port : 1984);
    }

    SD_LOG("args parsed, calling config_load");
    Config cfg;
    if (config_load_from(&cfg, config_path) < 0) {
        SD_LOG("config_load FAILED (returned <0)");
        return 1;
    }
    SD_LOG("config_load OK: model=%d mem=%d", (int)cfg.model, cfg.memory_kb);
    /* Master debug enable from config. When off (default), dbg_getenv()
     * returns NULL for every call, neutering all ONE_K_TRACE_* /
     * ONE_K_CAP_TEXT / ONE_K_DUMP_* / ONE_K_RESET_SNA / ONE_K_TRACE_PANIC
     * hooks. Production env vars (CC_TABLES, FAKE_RTC, AUTOSTART_FRAMES,
     * PASTE_GAP) use plain getenv() and are unaffected. */
    g_debug_enabled = cfg.debug ? 1 : 0;

    /* Apply per-board ROM templates to rom_ext[]: every slot tagged
     * with an active board (m4/albireo/symbiface_ide-for-cyboard) gets
     * the board's template path loaded; slots whose only board is now
     * inactive get cleared. See config_apply_boards() and #103. */
    config_apply_boards(&cfg);
    SD_LOG("  rom_os=%s", cfg.rom_os);
    SD_LOG("  rom_basic=%s", cfg.rom_basic);
    SD_LOG("  rom_amsdos=%s [next: SDL_Init]", cfg.rom_amsdos);

    if (model_override != (CpcModel)-1)
        config_set_model(&cfg, model_override);
    if (crtc_override_set)
        cfg.crtc_type = crtc_override;
    if (memory_override)
        cfg.memory_kb = memory_override;
    if (dd1_override)
        config_apply_dd1(&cfg, true);
    if (disk_a_arg) snprintf(cfg.disk_a, sizeof(cfg.disk_a), "%s", disk_a_arg);
    if (disk_b_arg) snprintf(cfg.disk_b, sizeof(cfg.disk_b), "%s", disk_b_arg);
    if (rom_os_arg) snprintf(cfg.rom_os, sizeof(cfg.rom_os), "%s", rom_os_arg);
    if (cartridge_arg)
        snprintf(cfg.cartridge, sizeof(cfg.cartridge), "%s", cartridge_arg);
    config_apply_model_constraints(&cfg);
    if (printer_pdf_dir_arg) {
        snprintf(cfg.pdf_printer_dir, sizeof(cfg.pdf_printer_dir), "%s", printer_pdf_dir_arg);
        cfg.pdf_printer = true;
    }
    if (printer_real_arg) {
        cfg.print_sink  = PRINTER_SINK_REAL_PRINTER;
        cfg.pdf_printer = true;   /* needed so capture is active */
    }
    /* web_cli (--web) already returned above via websvc_run(); reaching
     * this point means the classic single-CPC path — either fully
     * interactive, or headless-via-`web_gui=true` in the config file /
     * the F9 overlay toggle, neither of which forces --headless. */

    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* HIDAPI provides controller-specific extras, but basic CPC controls work
     * through the native OS joystick backend. Apply this before SDL_Init: SDL
     * chooses and probes joystick backends while initialising the subsystem. */
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_HIDAPI,
                            cfg.joystick_hidapi ? "1" : "0",
                            SDL_HINT_NORMAL);
    if (headless) {
        /* Truly windowless: force the offscreen video and dummy audio
         * drivers with OVERRIDE priority so a session's DISPLAY /
         * WAYLAND_DISPLAY / SDL_VIDEODRIVER cannot bring a window up. */
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen",
                                SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy",
                                SDL_HINT_OVERRIDE);
    }
    SD_LOG("calling SDL_Init(VIDEO|AUDIO|GAMEPAD)");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        SD_LOG("SDL_Init FAILED: %s", SDL_GetError());
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SD_LOG("SDL_Init OK; calling cpc_init");

    /* static: the CPC struct embeds 1 MB of RAM plus ROMs and buffers,
     * which exceeds the default 1 MB thread stack on Windows. BSS keeps
     * the same scope without stack pressure or heap bookkeeping. */
    static CPC cpc;
    if (cpc_build_from_config(&cpc, &cfg) < 0) {
        SD_LOG("cpc_build_from_config FAILED (rom_os=%s rom_basic=%s)", cfg.rom_os, cfg.rom_basic);
        fprintf(stderr, "Failed to initialise CPC (check ROM paths in ~/.config/1984/1984.conf)\n");
        SDL_Quit();
        return 1;
    }
    SD_LOG("cpc_init OK");
    cpc.display.offscreen = headless;
    notify_init();
    notify_set_mode(cfg.notifications);
    RealTapeMode real_tape_mode =
        cfg.tinker && !cpc_model_is_console(cpc.model) &&
        (cpc_model_has_builtin_tape(cpc.model) || cfg.external_tape)
            ? cfg.real_tape_mode : REAL_TAPE_OFF;
    if (real_tape_mode_has_input(real_tape_mode) &&
        cfg.real_tape_wav[0] &&
        !real_tape_source_load_wav(&cpc.real_tape,
                                   cfg.real_tape_wav)) {
        notify_post("Cannot load cassette WAV: %s",
                    real_tape_error(&cpc.real_tape));
        cfg.real_tape_wav[0] = '\0';
    }
    if (!real_tape_configure(&cpc.real_tape, real_tape_mode,
            cfg.real_tape_input_device,
            cfg.real_tape_output_source,
            cfg.real_tape_output_target, cfg.real_tape_output_device,
            cfg.real_tape_input_gain, cfg.real_tape_output_level,
            cfg.real_tape_audible_monitor,
            cfg.real_tape_visual_monitor)) {
        notify_post("Real cassette unavailable: %s",
                    real_tape_error(&cpc.real_tape));
    }
    net4cpc_tap_sync(&cfg, tap_dev_arg);
    apply_led_enables(&cfg);

    /* Apply --rom-slot=N:PATH overrides from CLI */
    for (int i = 0; i < rom_slot_count; i++) {
        if (mem_load_rom_ext(&cpc.mem, rom_slots[i].slot, rom_slots[i].path) < 0)
            fprintf(stderr, "1984: failed to load ROM slot %d: %s\n",
                    rom_slots[i].slot, rom_slots[i].path);
    }

    /* Camera shutter SFX — loaded from embedded WAV data in shutter_wav.h.
     * sfx_buf/sfx_buf_len hold the decoded PCM so it can be replayed on each F4 press.
     * A dedicated logical device stream is opened; SDL3 mixes it with the PSG stream. */
    SDL_AudioStream *sfx_stream = NULL;
    Uint8  *sfx_buf     = NULL;
    Uint32  sfx_buf_len = 0;
    {
        SDL_AudioSpec sfx_spec;
        SDL_IOStream *io = SDL_IOFromConstMem(shutter_wav, shutter_wav_len);
        if (io && SDL_LoadWAV_IO(io, true, &sfx_spec, &sfx_buf, &sfx_buf_len)) {
            sfx_stream = SDL_OpenAudioDeviceStream(
                SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &sfx_spec, NULL, NULL);
            if (sfx_stream)
                SDL_ResumeAudioStreamDevice(sfx_stream);
        }
    }

    SD_LOG("ROMs/disks loaded; calling overlay_init");
    Overlay overlay;
    overlay_init(&overlay, &cfg, &cpc, sdl_fm);
    SD_LOG("overlay_init OK");

    HostMount host_mount = {0};   /* F10 toggle state; see host_mount.c */
    const bool host_mount_available = host_mount_supported();

    Monitor *monitor = monitor_create(&cpc);
    if (monitor_pty) {
        const char *pty_path = monitor_pty_open(monitor);
        if (pty_path)
            fprintf(stderr, "1984: monitor PTY: %s  (minicom -b 9600 -D %s)\n",
                    pty_path, pty_path);
        else
            fprintf(stderr, "1984: failed to open monitor PTY\n");
    }

    Paste paste;
    paste_init(&paste);

    webgui_init(&cpc, &cfg, &paste);
    webgui_set_log(false);   /* --web now goes through websvc_run(); this path is toast-only */
    if (cfg.web_gui)
        webgui_start(cfg.web_port);

    if (kbd_pty_enabled) {
        const char *p = kbd_pty_open();
        if (p) fprintf(stderr, "1984: kbd PTY: %s\n", p);
        else   fprintf(stderr, "1984: failed to open kbd PTY\n");
    }
    if (ocr_monitor_enabled) {
        screen_text_init(&cpc);
        screen_text_set_enabled(true);
        fprintf(stderr, "1984: OCR monitor enabled (screen-text → kbd PTY)\n");
    }

    Joy joy;
    joy_init(&joy);

    /* --joy-script: deterministic scripted joystick (row 9), the joystick analogue
     * of --paste. Drives automated UI tests headlessly (e.g. sweep the GEOBENCH
     * pointer to a screen edge to reproduce a moving-cursor artifact). */
    JoyScript joyscript;
    bool have_joyscript = false;
    if (joyscript_arg) {
        if (joyscript_init(&joyscript, joyscript_arg)) {
            have_joyscript = true;
            fprintf(stderr, "[joy-script] %d step(s) queued\n", joyscript.nsteps);
        } else {
            fprintf(stderr, "%s: invalid --joy-script spec\n", argv[0]);
            return 1;
        }
    }

    /* --key-script: deterministic scripted CPC keys, the keyboard analogue
     * of --joy-script. Unlike --paste it is not cancelled by --load-sna. */
    static KeyScript keyscript;
    bool have_keyscript = false;
    if (keyscript_arg) {
        if (keyscript_init(&keyscript, keyscript_arg)) {
            have_keyscript = true;
            fprintf(stderr, "[key-script] %d step(s) queued\n", keyscript.nsteps);
        } else {
            fprintf(stderr, "%s: invalid --key-script spec\n", argv[0]);
            return 1;
        }
    }

    /* --pilot: live host-PTY auto-pilot for the mouse pointer / joystick. */
    Pilot pilot;
    pilot.fd = -1;
    if (pilot_enabled)
        pilot_open(&pilot, pilot_link, pilot_target0, pilot_reply_stderr);

    /* Load a snapshot AFTER all machine init (ROMs, IDE, Albireo, joysticks
     * etc.) is done — the snapshot overrides only the CPU + GA + CRTC + PPI
     * + RAM state. Suppress autostart/paste so a typed sequence doesn't fight
     * the loaded snapshot's PC. */
    bool snapshot_loaded = false;
    if (load_sna_arg) {
        if (snapshot_load(&cpc, load_sna_arg) == 0) {
            autostart = NULL;
            paste_arg = NULL;
            snapshot_loaded = true;
        }
    }

    bool fullscreen     = cfg.fullscreen;
    bool mouse_captured = false;
    SDL_WindowID display_window_id = SDL_GetWindowID(cpc.display.window);
    display_set_smoothing(&cpc.display, cfg.fullscreen_smoothing);
    display_set_crt(&cpc.display, cfg.real_crt, cfg.crt_scanlines,
                    cfg.crt_brightness, cfg.crt_contrast,
                    cfg.crt_red, cfg.crt_green, cfg.crt_blue);
    if (fullscreen)
        SDL_SetWindowFullscreen(cpc.display.window, true);

    /* Frames to wait before injecting autostart text (matches caprice32 timing).
     * ONE_K_AUTOSTART_FRAMES overrides for headless QA scripts that need a
     * larger margin (paste before BASIC Ready is silently dropped). */
    AutostartSource autostart_source = paste_arg ? AUTOSTART_PASTE
                                         : autostart ? AUTOSTART_CLI
                                                     : AUTOSTART_NONE;
    int autostart_countdown = autostart_source == AUTOSTART_NONE
                            ? 0 : autostart_delay_frames();
    if (autostart_source == AUTOSTART_NONE && !snapshot_loaded)
        arm_disk_session_autostart(&overlay, &cpc,
                                   &autostart_source,
                                   &autostart_countdown);

    /* Host pacer. A normal CPC frame is 20 ms, but software can program a
     * different CRTC frame length. Pace from the CPU cycles cpc_frame()
     * actually consumed so video stays locked to the 4 MHz audio clock. */
#define FRAME_NS 20000000ULL
    Uint64 next_frame = SDL_GetTicksNS();

    int  frame_count = 0;
    bool running = true;
    if (gifout_arg)            /* --gif-out: record from boot (finalised on exit) */
        videocap_start(gifout_arg, cfg.gif_width, cfg.gif_fps,
                       cfg.gif_ffmpeg);
    if (audioout_arg)
        audiocap_start(audioout_arg);
    SD_LOG("entering main loop — startup complete");
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            /* #129 instrumentation: log every host-side SDL event with
             * frame number + a short type name. Used to test the
             * hypothesis that interactive boots are non-deterministic
             * because spurious window/keyboard/mouse events from X11
             * fire at variable frames and shift HDCPM's boot path.
             * Gated on ONE_K_TRACE_SDL_EV so it costs nothing in
             * normal use. */
            if (dbg_getenv("ONE_K_TRACE_SDL_EV")) {
                const char *name = NULL;
                switch (ev.type) {
                case SDL_EVENT_QUIT:                  name = "QUIT"; break;
                case SDL_EVENT_KEY_DOWN:              name = "KEY_DOWN"; break;
                case SDL_EVENT_KEY_UP:                name = "KEY_UP"; break;
                case SDL_EVENT_MOUSE_MOTION:          name = "MOUSE_MOTION"; break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:     name = "MOUSE_BUTTON_DOWN"; break;
                case SDL_EVENT_MOUSE_BUTTON_UP:       name = "MOUSE_BUTTON_UP"; break;
                case SDL_EVENT_MOUSE_WHEEL:           name = "MOUSE_WHEEL"; break;
                case SDL_EVENT_WINDOW_SHOWN:          name = "WINDOW_SHOWN"; break;
                case SDL_EVENT_WINDOW_HIDDEN:         name = "WINDOW_HIDDEN"; break;
                case SDL_EVENT_WINDOW_EXPOSED:        name = "WINDOW_EXPOSED"; break;
                case SDL_EVENT_WINDOW_MOVED:          name = "WINDOW_MOVED"; break;
                case SDL_EVENT_WINDOW_RESIZED:        name = "WINDOW_RESIZED"; break;
                case SDL_EVENT_WINDOW_MINIMIZED:      name = "WINDOW_MINIMIZED"; break;
                case SDL_EVENT_WINDOW_MAXIMIZED:      name = "WINDOW_MAXIMIZED"; break;
                case SDL_EVENT_WINDOW_RESTORED:       name = "WINDOW_RESTORED"; break;
                case SDL_EVENT_WINDOW_MOUSE_ENTER:    name = "WINDOW_MOUSE_ENTER"; break;
                case SDL_EVENT_WINDOW_MOUSE_LEAVE:    name = "WINDOW_MOUSE_LEAVE"; break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:   name = "WINDOW_FOCUS_GAINED"; break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:     name = "WINDOW_FOCUS_LOST"; break;
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:name = "WINDOW_CLOSE_REQUESTED"; break;
                case SDL_EVENT_DROP_FILE:             name = "DROP_FILE"; break;
                case SDL_EVENT_GAMEPAD_ADDED:         name = "GAMEPAD_ADDED"; break;
                case SDL_EVENT_GAMEPAD_REMOVED:       name = "GAMEPAD_REMOVED"; break;
                case SDL_EVENT_GAMEPAD_BUTTON_DOWN:   name = "GAMEPAD_BUTTON_DOWN"; break;
                case SDL_EVENT_GAMEPAD_BUTTON_UP:     name = "GAMEPAD_BUTTON_UP"; break;
                case SDL_EVENT_GAMEPAD_AXIS_MOTION:   name = "GAMEPAD_AXIS_MOTION"; break;
                case SDL_EVENT_GAMEPAD_REMAPPED:      name = "GAMEPAD_REMAPPED"; break;
                case SDL_EVENT_KEYBOARD_ADDED:        name = "KEYBOARD_ADDED"; break;
                case SDL_EVENT_KEYBOARD_REMOVED:      name = "KEYBOARD_REMOVED"; break;
                case SDL_EVENT_MOUSE_ADDED:           name = "MOUSE_ADDED"; break;
                case SDL_EVENT_MOUSE_REMOVED:         name = "MOUSE_REMOVED"; break;
                case SDL_EVENT_JOYSTICK_ADDED:        name = "JOYSTICK_ADDED"; break;
                case SDL_EVENT_JOYSTICK_REMOVED:      name = "JOYSTICK_REMOVED"; break;
                case SDL_EVENT_TEXT_INPUT:            name = "TEXT_INPUT"; break;
                case SDL_EVENT_TEXT_EDITING:          name = "TEXT_EDITING"; break;
                }
                if (name) {
                    /* For KEY events log the scancode + repeat flag so
                     * we can spot auto-repeat decay from before launch. */
                    if (ev.type == SDL_EVENT_KEY_DOWN ||
                        ev.type == SDL_EVENT_KEY_UP) {
                        fprintf(stderr, "[SDL_EV] frame=%d type=%s scancode=%u repeat=%u\n",
                                frame_count, name,
                                (unsigned)ev.key.scancode,
                                (unsigned)ev.key.repeat);
                    } else {
                        fprintf(stderr, "[SDL_EV] frame=%d type=%s\n",
                                frame_count, name);
                    }
                } else {
                    fprintf(stderr, "[SDL_EV] frame=%d type=0x%X (other)\n",
                            frame_count, (unsigned)ev.type);
                }
                fflush(stderr);
            }

            if (ev.type == SDL_EVENT_QUIT) {
                running = false;
                continue;
            }

            if (!mouse_captured) {
                if (ev.type == SDL_EVENT_MOUSE_MOTION &&
                    ev.motion.windowID == display_window_id) {
                    leds_set_mouse_position((int)ev.motion.x,
                                            (int)ev.motion.y, true);
                } else if ((ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                            ev.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                           ev.button.windowID == display_window_id) {
                    leds_set_mouse_position((int)ev.button.x,
                                            (int)ev.button.y, true);
                } else if (ev.type == SDL_EVENT_WINDOW_MOUSE_LEAVE &&
                           ev.window.windowID == display_window_id) {
                    leds_set_mouse_position(0, 0, false);
                }
            }

            /* Mouse events when captured — route to CPC mouse state, skip other handlers */
            if (mouse_captured) {
                if (ev.type == SDL_EVENT_MOUSE_MOTION ||
                    ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    ev.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                    ev.type == SDL_EVENT_WINDOW_MOUSE_LEAVE)
                    leds_set_mouse_position(0, 0, false);
                if (ev.type == SDL_EVENT_MOUSE_MOTION) {
                    if (cpc.symbiface_mouse)
                        mouse_move(&cpc.mouse, (int)ev.motion.xrel, (int)ev.motion.yrel);
                    if (cpc.albireo_mouse)
                        ch376_mouse_move(&cpc.ch376, (int)ev.motion.xrel, (int)ev.motion.yrel);
                    if (cpc.amx_mouse)
                        amx_move(&cpc.amx, (int)ev.motion.xrel, (int)ev.motion.yrel);
                    continue;
                }
                if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                    int btn = (ev.button.button == SDL_BUTTON_LEFT)   ? 0 :
                              (ev.button.button == SDL_BUTTON_RIGHT)  ? 1 :
                              (ev.button.button == SDL_BUTTON_MIDDLE) ? 2 : -1;
                    bool pressed = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                    if (btn >= 0) {
                        if (cpc.symbiface_mouse)
                            mouse_button(&cpc.mouse, btn, pressed);
                        if (cpc.albireo_mouse)
                            ch376_mouse_button(&cpc.ch376, btn, pressed);
                        if (cpc.amx_mouse)
                            amx_button(&cpc.amx, &cpc.kbd, btn, pressed);
                    }
                    continue;
                }
                if (ev.type == SDL_EVENT_MOUSE_WHEEL) {
                    if (cpc.symbiface_mouse)
                        mouse_scroll(&cpc.mouse, (int)ev.wheel.y);
                    continue;
                }
                /* Ctrl+Enter releases mouse capture — do not pass Enter to CPC */
                if (ev.type == SDL_EVENT_KEY_DOWN &&
                    ev.key.scancode == SDL_SCANCODE_RETURN &&
                    (SDL_GetModState() & SDL_KMOD_CTRL)) {
                    set_mouse_capture(cpc.display.window, false,
                                      &mouse_captured, cpc.model);
                    if (cpc.amx_mouse)   /* drop any held fire/pulse bits on row 9 */
                        amx_reset(&cpc.amx, &cpc.kbd);
                    continue;
                }
            }

            /* Click in emulator window captures mouse when a pointer device is
             * active: the SYMBiFACE II PS/2 mouse, the Albireo USB HID mouse,
             * or the AMX joystick-port mouse. Ctrl+Enter releases capture. */
            if (!mouse_captured &&
                (cpc.symbiface_mouse || cpc.albireo_mouse || cpc.amx_mouse) &&
                !overlay.visible &&
                ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                ev.button.windowID == SDL_GetWindowID(cpc.display.window)) {
                set_mouse_capture(cpc.display.window, true,
                                  &mouse_captured, cpc.model);
                leds_set_mouse_position(0, 0, false);
                int btn = (ev.button.button == SDL_BUTTON_LEFT)   ? 0 :
                          (ev.button.button == SDL_BUTTON_RIGHT)  ? 1 :
                          (ev.button.button == SDL_BUTTON_MIDDLE) ? 2 : -1;
                if (btn >= 0) {
                    if (cpc.symbiface_mouse)
                        mouse_button(&cpc.mouse, btn, true);
                    if (cpc.albireo_mouse)
                        ch376_mouse_button(&cpc.ch376, btn, true);
                    if (cpc.amx_mouse)
                        amx_button(&cpc.amx, &cpc.kbd, btn, true);
                }
                continue;
            }

            /* Joystick/gamepad events. Always processed so pads open/close and
             * stay in sync; while the AMX mouse owns the joystick port (row 9)
             * we pass NULL so the pad doesn't drive CPC joystick 1 — otherwise
             * a pad hotplugged during AMX mode would never open and stay dead
             * after switching back to Joystick. */
            if (joy_handle_event(&joy, &ev, cpc.amx_mouse ? NULL : &cpc.kbd))
                continue;
            /* Monitor window gets its own events */
            if (monitor_handle_event(monitor, &ev))
                continue;
            /* F9 opens overlay — release mouse capture first so UI is usable */
            if (mouse_captured && ev.type == SDL_EVENT_KEY_DOWN &&
                    ev.key.scancode == SDL_SCANCODE_F9)
                set_mouse_capture(cpc.display.window, false,
                                  &mouse_captured, cpc.model);
            /* Overlay gets first crack at every key event */
            if (overlay_handle_event(&overlay, &ev))
                continue;
            /* Pass remaining key events to the CPC */
            if (ev.type == SDL_EVENT_KEY_DOWN) {
                /* Ctrl + or Ctrl - : step the window size by one integer
                 * scale unit (1× CPC native … 4×). The SDL key for "=/+"
                 * is EQUALS regardless of shift state; KP_PLUS / KP_MINUS
                 * cover the numeric keypad. */
                bool ctrl = (ev.key.mod & SDL_KMOD_CTRL) != 0;
                bool key_plus  = (ev.key.scancode == SDL_SCANCODE_EQUALS
                               || ev.key.scancode == SDL_SCANCODE_KP_PLUS);
                bool key_minus = (ev.key.scancode == SDL_SCANCODE_MINUS
                               || ev.key.scancode == SDL_SCANCODE_KP_MINUS);
                if (ctrl && (key_plus || key_minus)) {
                    cfg.scale += key_plus ? 1 : -1;
                    if (cfg.scale < 1) cfg.scale = 1;
                    if (cfg.scale > 4) cfg.scale = 4;
                    SDL_SetWindowSize(cpc.display.window,
                                      WINDOW_W * cfg.scale,
                                      WINDOW_H * cfg.scale + LED_BAR_HEIGHT);
                    continue;
                }
                if (ev.key.scancode == SDL_SCANCODE_F12) {
                    running = false;
                } else if (ev.key.scancode == SDL_SCANCODE_F8) {
                    if (monitor_is_open(monitor))
                        monitor_handle_event(monitor,
                            &(SDL_Event){.type=SDL_EVENT_WINDOW_CLOSE_REQUESTED,
                                         .window.windowID=monitor_window_id(monitor)});
                    else
                        monitor_open(monitor);
                } else if (ev.key.scancode == SDL_SCANCODE_F11) {
                    fullscreen = !fullscreen;
                    SDL_SetWindowFullscreen(cpc.display.window, fullscreen);
                } else if (ev.key.scancode == SDL_SCANCODE_F4) {
                    char path[256];
                    char tmp[256];
                    strncpy(tmp, argv[0], sizeof(tmp) - 1);
                    tmp[sizeof(tmp) - 1] = '\0';
                    snprintf(path, sizeof(path), "%s_%ld.ppm", basename(tmp), (long)time(NULL));
                    display_save_ppm(&cpc.display, path);
                    if (sfx_stream && sfx_buf) {
                        SDL_ClearAudioStream(sfx_stream);
                        SDL_PutAudioStreamData(sfx_stream, sfx_buf, (int)sfx_buf_len);
                    }
                } else if (ev.key.scancode == SDL_SCANCODE_F5) {
                    cpc_reset(&cpc);
                    arm_disk_session_autostart(&overlay, &cpc,
                                               &autostart_source,
                                               &autostart_countdown);
                } else if (ev.key.scancode == SDL_SCANCODE_F10) {
                    /* Toggle host-side card browse: pause the guest, mount
                     * every active FAT card image (M4 SD / IDE / Albireo)
                     * under /run/user/$UID/1984/<label>/ and open the host
                     * file manager. Press F10 again to unmount + cold-boot
                     * so the guest's stale FAT cache is dropped on resume. */
                    if (host_mount.active) {
                        host_mount_close(&host_mount);
                        cpc.paused = false;
                        overlay.needs_cold_boot = true;
                    } else if (host_mount_available) {
                        cpc.paused = true;
                        if (host_mount_open(&host_mount, &cfg)) {
                            host_mount.active = true;
                        } else {
                            cpc.paused = false;
                            fprintf(stderr,
                                "F10: nothing to mount (no active FAT card image)\n");
                        }
                    } else {
                        fprintf(stderr,
                            "F10: host card browsing requires Linux, xdg-open, "
                            "and udisks2 or libguestfs\n");
                    }
                } else if (ev.key.scancode == SDL_SCANCODE_F6) {
                    /* Toggle video capture. Auto-name in CWD when starting
                     * outside the overlay file picker. */
                    if (videocap_active()) {
                        videocap_stop();
                    } else {
                        char path[256];
                        time_t t = time(NULL);
                        struct tm *lt = localtime(&t);
                        if (lt)
                            strftime(path, sizeof(path),
                                     "1984-%Y%m%d-%H%M%S.gif", lt);
                        else
                            snprintf(path, sizeof(path), "1984-capture.gif");
                        videocap_start(path, cfg.gif_width, cfg.gif_fps,
                                       cfg.gif_ffmpeg);
                    }
                } else if (ev.key.scancode == SDL_SCANCODE_V &&
                           (SDL_GetModState() & SDL_KMOD_CTRL)) {
                    /* Release Ctrl from the CPC matrix before injecting text;
                     * otherwise the first character arrives as Ctrl+key. */
                    cpc_key_event(&cpc, SDL_SCANCODE_LCTRL, false);
                    cpc_key_event(&cpc, SDL_SCANCODE_RCTRL, false);
                    char *text = SDL_GetClipboardText();
                    if (text) { paste_text_raw(&paste, text); SDL_free(text); }
                } else {
                    if (cpc_trace_input)
                        fprintf(stderr, "[input] KEY_DOWN scancode=%d name=%s\n",
                                ev.key.scancode, SDL_GetScancodeName(ev.key.scancode));
                    cpc_key_event(&cpc, ev.key.scancode, true);
                }
            } else if (ev.type == SDL_EVENT_KEY_UP) {
                if (cpc_trace_input)
                    fprintf(stderr, "[input] KEY_UP   scancode=%d\n", ev.key.scancode);
                cpc_key_event(&cpc, ev.key.scancode, false);
            }
        }

        if (autostart_countdown > 0 && --autostart_countdown == 0) {
            if (autostart_source == AUTOSTART_PASTE) {
                /* --paste=TEXT: expand \n to real newline then inject */
                char buf[512];
                int j = 0;
                for (const char *p = paste_arg; *p && j < (int)sizeof(buf)-2; p++) {
                    if (p[0] == '\\' && p[1] == 'n') { buf[j++] = '\r'; buf[j++] = '\n'; p++; }
                    else buf[j++] = *p;
                }
                buf[j] = '\0';
                paste_text(&paste, buf);
            } else if (autostart_source == AUTOSTART_CLI) {
                char cmd[256];
                snprintf(cmd, sizeof(cmd), "run\"%s", autostart);
                paste_text(&paste, cmd);
            } else if (autostart_source == AUTOSTART_DISK_SESSION) {
                int drive;
                uint8_t user;
                const char *file;
                if (overlay_disk_autostart_get(&overlay, &drive,
                                               &user, &file)) {
                    char cmd[96];
                    if (user > 0)
                        snprintf(cmd, sizeof(cmd),
                                 "|%c\n|user,%u\nrun\"%s",
                                 drive ? 'b' : 'a', (unsigned)user, file);
                    else
                        snprintf(cmd, sizeof(cmd), "|%c\nrun\"%s",
                                 drive ? 'b' : 'a', file);
                    paste_text(&paste, cmd);
                }
            }
            autostart_source = AUTOSTART_NONE;
        }

        overlay_tick(&overlay);
        bool disk_autostart_requested = !overlay.visible &&
            overlay_take_disk_autostart_request(&overlay);

        /* Auto-finish F10 mount session if the user ejected the card from
         * the file manager (Nautilus, Files, …). Same effect as a second
         * F10 press: tear down anything that's still mounted, unpause,
         * cold-boot to drop the guest's stale FAT cache. */
        if (host_mount.active &&
                host_mount_externally_unmounted(&host_mount)) {
            host_mount_close(&host_mount);
            cpc.paused = false;
            overlay.needs_cold_boot = true;
        }

        if (overlay.needs_cold_boot) {
            overlay.needs_cold_boot = false;
            cpc.model = cfg.model;
            cpc.mem.ram_size = cfg.memory_kb * 1024;
            if (cpc_model_is_console(cpc.model)) {
                disk_eject(&cpc.drive[0]);
                disk_eject(&cpc.drive[1]);
                tape_eject(&cpc.tape);
            } else {
                if (!cpc.drive[0].inserted && cfg.disk_a[0])
                    disk_load(&cpc.drive[0], cfg.disk_a);
                if (!cpc.drive[1].inserted && cfg.disk_b[0])
                    disk_load(&cpc.drive[1], cfg.disk_b);
            }
            if (cpc_model_is_plus(cpc.model))
                mem_load_cartridge(&cpc.mem, cfg.cartridge);
            else
                mem_load_rom(&cpc.mem, cfg.rom_os, cfg.rom_basic);
            /* AMSDOS is built-in on 6128 and supplied by DDI-1 on the 464;
             * config_set_model / config_apply_dd1 already nail rom_amsdos
             * to the right value, so just mirror it into the live ROM map. */
            if (!cpc_model_is_plus(cpc.model) && cfg.rom_amsdos[0])
                mem_load_amsdos(&cpc.mem, cfg.rom_amsdos);
            else
                mem_unload_amsdos(&cpc.mem);
            /* First unload every slot — covers any gate true→false
             * transition. The cfg.rom_ext paths stay intact so the next
             * re-enable reloads them. */
            for (int s = 0; s < ROM_EXT_COUNT; s++)
                mem_unload_rom_ext(&cpc.mem, s);
            /* Board-owned slots map on the MX4 bus; generic user slots need
             * the ROM Board. Mirrors the cold-boot loop above. */
            for (int s = 0; s < ROM_EXT_COUNT; s++) {
                if (s == M4_ROM_SLOT && cfg.m4) continue;
                if (!cfg.rom_ext[s][0]) continue;
                bool board_owned = cfg.rom_ext_boards[s][0] != '\0';
                if (board_owned ? cfg.mx4 : cfg.rom_board)
                    mem_load_rom_ext(&cpc.mem, s, cfg.rom_ext[s]);
            }
            if (cfg.mx4 && cfg.m4) {
                char m4rom[512];
                config_default_m4rom(m4rom, sizeof(m4rom));
                mem_load_rom_ext(&cpc.mem, M4_ROM_SLOT, m4rom);
                memcpy(cpc.m4_card.cfg_mem,
                       &cpc.mem.rom_ext[M4_ROM_SLOT][0xF400 - 0xC000],
                       sizeof(cpc.m4_card.cfg_mem));
                m4_install_helper_shim(&cpc.m4_card, &cpc.mem);
            }
            SDL_SetWindowTitle(cpc.display.window, title_for_model(cpc.model));
            cpc.mx4              = cfg.mx4;
            cpc_set_video_source(&cpc, cfg.powergraph_video_source);
            if (cpc_set_powergraph_v9990(
                    &cpc, cfg.mx4 && cfg.powergraph_v9990) != 0) {
                fprintf(stderr,
                        "1984: failed to initialise PowerGraph V9990\n");
                cfg.powergraph_v9990 = false;
            }
            cpc.net4cpc          = cfg.net4cpc;
            cpc.rtc              = cfg.rtc;
            net4cpc_tap_sync(&cfg, tap_dev_arg);
            /* See boot-time comment: these MX4 cards gate on the bus alone. */
            cpc.symbiface_ide    = cfg.symbiface_ide   && cfg.mx4;
            cpc.symbiface_mouse  = cfg.symbiface_mouse && cfg.mx4;
            cpc.amx_mouse        = (cfg.fallback_input == FALLBACK_AMX_MOUSE);
            cpc.m4               = cfg.m4              && cfg.mx4;
            cpc.symbnet          = cfg.symbnet;
            if (cpc.m4 && cfg.m4_path[0])
                snprintf(cpc.m4_card.root, M4_PATH_MAX, "%s", cfg.m4_path);
            if (cpc.m4)
                m4_set_image(&cpc.m4_card, cfg.m4_image);
            ide_close(&cpc.ide_chip);
            if (cpc.symbiface_ide && cfg.ide_image[0])
                ide_open(&cpc.ide_chip, cfg.ide_image);
            cpc.albireo       = cfg.albireo && cfg.mx4;
            cpc.albireo_mouse = cpc.albireo && cfg.albireo_mouse;
            cpc.ch376.has_mouse   = cpc.albireo_mouse;
            cpc.ch376_b.has_mouse = false;
            ch376_close(&cpc.ch376);
            ch376_close(&cpc.ch376_b);
            if (cpc.albireo && cfg.albireo_image[0]) {
                CH376 *storage = cpc.albireo_mouse ? &cpc.ch376_b : &cpc.ch376;
                ch376_open(storage, cfg.albireo_image);
            }
            ch376_disable_disk_read = cfg.albireo_disable_disk_read ? 1 : 0;
            /* PICOTRON shares the USIfAC's ports and wins over it. */
            if (cfg.picotron && cfg.usifac) {
                cfg.usifac = false;
                cfg.perryfi = false;
            }
            picotron_shutdown(&cpc.picotron);
            picotron_init(&cpc.picotron, cfg.mx4 && cfg.picotron,
                          cfg.picotron_backend, cfg.picotron_tcp_port,
                          cfg.picotron_pty_link, cfg.picotron_ssid,
                          cfg.picotron_autojoin);
            usifac_shutdown(&cpc.usifac);
            usifac_init(&cpc.usifac, cfg.mx4 && cfg.usifac,
                        cfg.usifac_backend, cfg.usifac_tcp_port,
                        cfg.usifac_pty_link);
            perryfi_shutdown(&cpc.perryfi);
            perryfi_init(&cpc.perryfi,
                         cfg.mx4 && cfg.usifac && cfg.perryfi);
            usifac_attach_perryfi(&cpc.usifac, &cpc.perryfi);
            if (cpc.albireo && cpc.m4) {
                cpc.m4 = false;
                cfg.m4 = false;
            }
            apply_led_enables(&cfg);
            tape_eject(&cpc.tape);
            if (!cpc_model_is_console(cpc.model) && cfg.tape[0] &&
                    (cpc_model_has_builtin_tape(cpc.model) || cfg.external_tape))
                tape_load(&cpc.tape, cfg.tape);
            /* Release mouse capture on cold boot */
            if (mouse_captured)
                set_mouse_capture(cpc.display.window, false,
                                  &mouse_captured, cpc.model);
            net4cpc_reset();
            cpc_reset(&cpc);
            arm_disk_session_autostart(&overlay, &cpc,
                                       &autostart_source,
                                       &autostart_countdown);
        } else if (disk_autostart_requested) {
            cpc_reset(&cpc);
            arm_disk_session_autostart(&overlay, &cpc,
                                       &autostart_source,
                                       &autostart_countdown);
        }

        monitor_pty_tick(monitor);
        kbd_pty_tick(&paste);
        screen_text_tick(&cpc);
        if (cpc_model_has_keyboard(cpc.model))
            paste_tick(&paste, &cpc.kbd);
        if (have_joyscript) joyscript_tick(&joyscript, &cpc.kbd);
        if (have_keyscript) keyscript_tick(&keyscript, &cpc.kbd);
        pilot_tick(&pilot, &cpc, &cpc.display, &paste);
        bool was_paused   = cpc.paused;
        bool was_stepping = cpc.step_once;
        net4cpc_poll();
        usifac_poll(&cpc.usifac);
        perryfi_poll(&cpc.perryfi);
        picotron_poll(&cpc.picotron);
        webgui_poll();
        printer_tick(&cpc.printer);
        real_tape_pump(&cpc.real_tape);
        int emulated_cycles = cpc_frame(&cpc);
        /* --no-throttle: the audio device still drains in real time, so drop
         * the frame's live audio rather than let the queue grow without
         * bound. --audio-out and the web stream have their own paths. */
        if (no_throttle && cpc.audio_stream)
            SDL_ClearAudioStream(cpc.audio_stream);
        if (trace_v9990 && cpc.v9990.enabled) {
            static u8 previous_regs[4];
            static unsigned previous_width;
            static unsigned previous_height;
            static bool previous_active;
            static bool trace_seen;
            const u8 current_regs[4] = {
                cpc.v9990.registers[6], cpc.v9990.registers[7],
                cpc.v9990.registers[8], cpc.v9990.registers[13]
            };
            bool active = cpc_video_output_is_powergraph(&cpc);

            if (!trace_seen ||
                    memcmp(previous_regs, current_regs,
                           sizeof(previous_regs)) != 0 ||
                    previous_width != cpc.v9990.render_width ||
                    previous_height != cpc.v9990.render_height ||
                    previous_active != active) {
                fprintf(stderr,
                        "V9990: mode=%s render=%ux%u display=%s "
                        "output=%s R6=%02X R7=%02X R8=%02X R13=%02X\n",
                        v9990_mode_name(&cpc.v9990),
                        cpc.v9990.render_width, cpc.v9990.render_height,
                        v9990_display_active(&cpc.v9990) ? "on" : "off",
                        active ? "V9990" : "CPC",
                        current_regs[0], current_regs[1],
                        current_regs[2], current_regs[3]);
                memcpy(previous_regs, current_regs, sizeof(previous_regs));
                previous_width = cpc.v9990.render_width;
                previous_height = cpc.v9990.render_height;
                previous_active = active;
                trace_seen = true;
            }
        }
        Uint64 emulated_frame_ns = cpc_cycles_to_ns(&cpc, emulated_cycles);
        if (cpc.paused)
            emulated_frame_ns = FRAME_NS;
        pilot_post_frame(&pilot, &cpc, &cpc.display, frame_count + 1);
        /* Auto-open monitor on breakpoint hit */
        if (!was_paused && cpc.paused) {
            /* Debug hook: ONE_K_DUMP_RAM=/path/to/file writes physical RAM
             * to a file at every breakpoint pause (overwrites). Lets us
             * diff our RAM against WinAPE .sna byte-for-byte. */
            const char *dump_path = dbg_getenv("ONE_K_DUMP_RAM");
            if (dump_path) {
                FILE *fp = fopen(dump_path, "wb");
                if (fp) {
                    fwrite(cpc.mem.ram, 1, cpc.mem.ram_size, fp);
                    fclose(fp);
                    fprintf(stderr, "[ONE_K_DUMP_RAM] wrote %u bytes to %s at PC=%04X\n",
                            cpc.mem.ram_size, dump_path, cpc.cpu.pc);
                }
            }
            monitor_open(monitor);
            monitor_notify_break(monitor);
        } else if (was_stepping && cpc.paused) {
            monitor_notify_step(monitor);
        }
        /* DUMP_VIDEO_RAM=/path/file — once per frame, writes the base 64 KB
         * of RAM (the only memory the CRTC ever sees) plus the CRTC reg state
         * appended after byte 0x10000. Last frame wins; quit the emulator with
         * the corrupted screen still on display and the file captures it. */
        {
            const char *vram_path = dbg_getenv("DUMP_VIDEO_RAM");
            if (vram_path) {
                FILE *fp = fopen(vram_path, "wb");
                if (fp) {
                    fwrite(cpc.mem.ram, 1, cpc.mem.ram_size, fp);
                    fwrite(cpc.crtc.reg, 1, sizeof(cpc.crtc.reg), fp);
                    fclose(fp);
                }
            }
        }
        /* Video capture: grab the CPC framebuffer before the overlay draws
         * on top. GIF cadence follows emulated time and the selected profile;
         * WebM retains its native-frame capture path. */
        if (g_videocap_gif && videocap_gif_due(emulated_frame_ns)) {
            if (!gifcap_frame(g_videocap_gif, cpc.display.pixels))
                videocap_stop();
        }
        if (g_videocap_webm) {
            if (!webmcap_frame(g_videocap_webm, cpc.display.pixels))
                videocap_stop();
        }
        webgui_frame();
        /* Paused-state visual: greyscale the frozen frame and re-composite
         * it each iteration (cpc_frame early-returns when paused, so it
         * stops calling display_upload itself — the back buffer would
         * otherwise show undefined content after RenderPresent). The
         * PAUSED label is drawn below after overlay_render so it ends
         * up on top of everything. */
        static bool prev_paused = false;
        if (cpc.paused) {
            if (!prev_paused) display_apply_greyscale(&cpc.display);
            display_upload(&cpc.display);
        }
        prev_paused = cpc.paused;
        overlay_render(&overlay, cpc.display.renderer);
        overlay_render_real_tape_scope(&overlay, cpc.display.renderer);
        notify_tick((int)((emulated_frame_ns + 500000ULL) / 1000000ULL));
        if (cpc.paused)
            display_draw_paused_label(&cpc.display);
        /* Debug-mode FPS overlay (bottom-left, just above the LED bar).
         * Doubles as a visual marker that debug machinery is live. */
        if (g_debug_enabled) {
            static Uint64 last_ns = 0;
            static int    samples = 0;
            static float  fps_smooth = 0.0f;
            Uint64 now = SDL_GetTicksNS();
            if (last_ns) {
                float dt_s = (now - last_ns) / 1.0e9f;
                if (dt_s > 0.0f) {
                    float fps_inst = 1.0f / dt_s;
                    /* exponential smoothing — alpha=0.05 ≈ 1 s window at 50 Hz */
                    if (samples == 0) fps_smooth = fps_inst;
                    else              fps_smooth = fps_smooth * 0.95f + fps_inst * 0.05f;
                    samples++;
                }
            }
            last_ns = now;
            int ww, wh;
            SDL_GetWindowSize(cpc.display.window, &ww, &wh);
            int bar_h = 24; /* LED_BAR_HEIGHT; keep in sync with display.c */
            if (bar_h > wh / 4) bar_h = wh / 4;
            char buf[64];
            snprintf(buf, sizeof(buf), "DBG  %.1f fps", (double)fps_smooth);
            /* black drop-shadow for readability over any background */
            SDL_SetRenderDrawColor(cpc.display.renderer, 0, 0, 0, 255);
            SDL_RenderDebugText(cpc.display.renderer, 7.0f,
                                (float)(wh - bar_h - 12), buf);
            SDL_SetRenderDrawColor(cpc.display.renderer, 0xFF, 0xC0, 0x40, 255);
            SDL_RenderDebugText(cpc.display.renderer, 6.0f,
                                (float)(wh - bar_h - 13), buf);
            (void)ww;
        }
        /* In-window footer strip: a dark band just above the LED bar
         * with the model name in red+bold and F-key hints in white.
         * The OS title bar stays minimal ("1984"). */
        {
            const char *model_str = cpc_model_name(cpc.model);
            const char *keys = host_mount_available
                ? "  F4=screenshot  F5=reset  F6=capture  F8=monitor  "
                  "F9=options  F10=cards  F11=fullscreen  F12=quit"
                : "  F4=screenshot  F5=reset  F6=capture  F8=monitor  "
                  "F9=options  F11=fullscreen  F12=quit";

            int hdr_ww, hdr_wh;
            SDL_GetWindowSize(cpc.display.window, &hdr_ww, &hdr_wh);
            const float strip_h = 16.0f;
            const float led_bar = 24.0f; /* LED_BAR_HEIGHT */
            float strip_y = (float)hdr_wh - led_bar - strip_h;
            float text_y  = strip_y + 4.0f;
            SDL_FRect strip = { 0.0f, strip_y, (float)hdr_ww, strip_h };
            SDL_SetRenderDrawBlendMode(cpc.display.renderer, SDL_BLENDMODE_NONE);
            SDL_SetRenderDrawColor(cpc.display.renderer, 0x10, 0x10, 0x14, 255);
            SDL_RenderFillRect(cpc.display.renderer, &strip);

            /* Centre the model+keys block horizontally. SDL3's debug
             * font cell is 8 px wide. */
            float text_w = (float)(strlen(model_str) + strlen(keys)) * 8.0f;
            float model_x = ((float)hdr_ww - text_w) * 0.5f;
            if (model_x < 0.0f) model_x = 0.0f;
            float keys_x  = model_x + (float)strlen(model_str) * 8.0f;

            /* Model name in bold-red: render twice with 1-px X offset so
             * the SDL debug font looks heavier. */
            SDL_SetRenderDrawColor(cpc.display.renderer, 0xFF, 0x40, 0x40, 255);
            SDL_RenderDebugText(cpc.display.renderer, model_x,        text_y, model_str);
            SDL_RenderDebugText(cpc.display.renderer, model_x + 1.0f, text_y, model_str);

            /* F-key hints: light grey, drawn right after the model string. */
            SDL_SetRenderDrawColor(cpc.display.renderer, 0xE0, 0xE0, 0xE0, 255);
            SDL_RenderDebugText(cpc.display.renderer, keys_x, text_y, keys);
        }
        {
            int ww, wh;
            SDL_GetWindowSize(cpc.display.window, &ww, &wh);
            leds_render_hover(cpc.display.renderer, ww, wh);
        }
        notify_render(cpc.display.renderer);
        display_flip(&cpc.display);
        monitor_render(monitor);

        frame_count++;
        if (exit_after >= 0 && frame_count >= exit_after)
            running = false;        /* --exit-after: deterministic headless quit */
        if (trace_io && frame_count == 210)
            cpc_trace_io = 1;
        if (trace_io && frame_count == 600)
            cpc_trace_io = 0;
        /* At frame 700, dump what the GA palette looks like and sample screen */
        if (trace_io && frame_count == 700) {
            fprintf(stderr, "=== GA palette (inks) ===\n");
            for (int i = 0; i <= 16; i++)
                fprintf(stderr, "  ink[%2d] = hw%d\n", i, cpc.ga.ink[i]);
            /* Histogram of screen byte values */
            int hist[256] = {0};
            for (int i = 0; i < 0x4000; i++) hist[cpc.mem.ram[0xC000+i]]++;
            fprintf(stderr, "=== Screen byte histogram (non-zero) ===\n");
            for (int i = 1; i < 256; i++)
                if (hist[i]) fprintf(stderr, "  [%02X] = %d\n", i, hist[i]);
        }
        if (screenshot_frame >= 0 && frame_count == screenshot_frame) {
            display_save_ppm(&cpc.display, screenshot_path);
            if (dbg_getenv("ONE_K_DUMP_PC")) {
                fprintf(stderr, "[pc-dump] frame=%d PC=%04X SP=%04X AF=%04X BC=%04X DE=%04X HL=%04X IFF1=%d halted=%d\n",
                        frame_count, cpc.cpu.pc, cpc.cpu.sp, cpc.cpu.af,
                        cpc.cpu.bc, cpc.cpu.de, cpc.cpu.hl,
                        (int)cpc.cpu.iff1, (int)cpc.cpu.halted);
                fprintf(stderr, "[pc-dump] stack: ");
                for (int i = 0; i < 16; i++) {
                    u16 a = (u16)(cpc.cpu.sp + i);
                    fprintf(stderr, "%02X ", cpc.mem.ram[a & 0xFFFF]);
                }
                fprintf(stderr, "\n");
                fprintf(stderr, "[pc-dump] code at PC (Z80 view): ");
                for (int i = 0; i < 16; i++) {
                    u16 a = (u16)(cpc.cpu.pc + i);
                    fprintf(stderr, "%02X ", cpc.bus.mem_read(cpc.bus.ctx, a));
                }
                fprintf(stderr, "\n");
                fprintf(stderr, "[pc-dump] code at 0x100: ");
                for (int i = 0; i < 64; i++) {
                    fprintf(stderr, "%02X ", cpc.bus.mem_read(cpc.bus.ctx, 0x100 + i));
                }
                fprintf(stderr, "\n");
                fprintf(stderr, "[pc-dump] mem BE00-BE7F (Z80 view):\n");
                for (int row = 0; row < 8; row++) {
                    fprintf(stderr, "[pc-dump] %04X: ", 0xBE00 + row*16);
                    for (int col = 0; col < 16; col++) {
                        fprintf(stderr, "%02X ", cpc.bus.mem_read(cpc.bus.ctx, 0xBE00 + row*16 + col));
                    }
                    fprintf(stderr, "\n");
                }
            }
            running = false;
        }
        if (save_sna_frame >= 0 && frame_count == save_sna_frame) {
            snapshot_save(&cpc, save_sna_path);
            /* Don't exit — let the user combine with --screenshot-at if they
             * want both. If they want to exit after the snapshot they can use
             * a screenshot-at at the same frame, or rely on --exit-after. */
            save_sna_frame = -1;
        }
        if (save_sna_ide_cmd >= 0) {
            extern u32 ide_cmd_count_for_crash_trace;
            if ((int)ide_cmd_count_for_crash_trace >= save_sna_ide_cmd) {
                snapshot_save(&cpc, save_sna_ide_path);
                save_sna_ide_cmd = -1;
            }
        }

        /* Sleep until the amount of real time represented by this emulated
         * frame has elapsed. This also prevents SDL's audio queue growing
         * when a game uses a CRTC frame longer than the standard 80K cycles. */
        next_frame += emulated_frame_ns;
        Uint64 now = SDL_GetTicksNS();
        if (no_throttle && !cpc.paused) {
            /* --no-throttle: no sleep; keep the deadline current so that a
             * pause (e.g. a breakpoint) is still paced in real time. */
            next_frame = now;
        } else if (now < next_frame) {
            SDL_DelayNS(next_frame - now);
        } else if (now > next_frame + 3 * emulated_frame_ns) {
            next_frame = now; /* reset if more than 3 frames behind */
        }
    }

    if (mouse_captured)
        SDL_SetWindowRelativeMouseMode(cpc.display.window, false);
    paste_free(&paste);
    if (have_joyscript) joyscript_free(&joyscript);
    if (have_keyscript) keyscript_free(&keyscript);
    joy_destroy(&joy);
    monitor_destroy(monitor);
    if (sfx_stream) SDL_DestroyAudioStream(sfx_stream);
    if (sfx_buf)    SDL_free(sfx_buf);
    videocap_stop();   /* finalise GIF if recording */
    audiocap_stop();   /* finalise WAV if recording */
    webgui_stop();
    printer_shutdown(&cpc.printer);
    perryfi_shutdown(&cpc.perryfi);
    picotron_shutdown(&cpc.picotron);
    overlay_quit(&overlay);
    cpc_destroy(&cpc);
    SDL_Quit();
    return 0;
}
