/* 1984 Amstrad CPC emulator
 * Copyright (c) 2026 Salvatore Bognanni
 * Copyright (c) 2026 Nick J. Date
 * Licensed under the GNU General Public License, version 2 (see LICENSE).
 */
#pragma once
#include <stdbool.h>
#include <stdlib.h>     /* dbg_getenv() wraps getenv() */
#include "types.h"
#include "z80.h"
#include "mem.h"
#include "gate_array.h"
#include "crtc.h"
#include "ppi.h"
#include "psg.h"
#include "kbd.h"
#include "display.h"
#include "fdc.h"
#include "disk.h"
#include "rtc.h"
#include "ide.h"
#include "mouse.h"
#include "amx.h"
#include "m4.h"
#include "symbnet.h"
#include "ch376.h"
#include "usifac.h"
#include "perryfi.h"
#include "picotron.h"
#include "tape.h"
#include "real_tape.h"
#include "printer.h"
#include "asic.h"
#include "remu.h"
#include "v9990.h"

typedef enum {
    MODEL_464,
    MODEL_664,
    MODEL_6128,
    MODEL_6128_PLUS,  /* SNA model value 3, matching Caprice32 */
    MODEL_464_PLUS,   /* internal extension; SNA stores this as Plus/3 */
    MODEL_GX4000      /* console extension; SNA stores this as Plus/3 */
} CpcModel;

typedef enum {
    CPC_VIDEO_SOURCE_AUTO = 0,
    CPC_VIDEO_SOURCE_INTERNAL,
    CPC_VIDEO_SOURCE_POWERGRAPH,
    CPC_VIDEO_SOURCE_COUNT
} CpcVideoSource;

static inline bool cpc_model_is_plus(CpcModel model) {
    return model == MODEL_464_PLUS || model == MODEL_6128_PLUS ||
           model == MODEL_GX4000;
}

static inline bool cpc_model_is_128k(CpcModel model) {
    return model == MODEL_6128 || model == MODEL_6128_PLUS;
}

static inline bool cpc_model_has_builtin_fdc(CpcModel model) {
    return model == MODEL_664 || model == MODEL_6128 ||
           model == MODEL_6128_PLUS;
}

static inline bool cpc_model_has_builtin_tape(CpcModel model) {
    return model == MODEL_464 || model == MODEL_464_PLUS;
}

static inline bool cpc_model_is_console(CpcModel model) {
    return model == MODEL_GX4000;
}

static inline bool cpc_model_has_keyboard(CpcModel model) {
    return !cpc_model_is_console(model);
}

static inline const char *cpc_model_name(CpcModel model) {
    switch (model) {
    case MODEL_464:       return "CPC 464";
    case MODEL_664:       return "CPC 664";
    case MODEL_6128:      return "CPC 6128";
    case MODEL_464_PLUS:  return "CPC 464 Plus";
    case MODEL_6128_PLUS: return "CPC 6128 Plus";
    case MODEL_GX4000:    return "GX4000";
    default:              return "CPC";
    }
}

static inline const char *cpc_model_config_name(CpcModel model) {
    switch (model) {
    case MODEL_464:       return "464";
    case MODEL_664:       return "664";
    case MODEL_6128:      return "6128";
    case MODEL_464_PLUS:  return "464plus";
    case MODEL_6128_PLUS: return "6128plus";
    case MODEL_GX4000:    return "gx4000";
    default:              return "6128";
    }
}

#define CPC_AUDIO_SAMPLE_RATE     44100
#define CPC_AUDIO_SAMPLES_FRAME   (CPC_AUDIO_SAMPLE_RATE / 50)
#define CPC_AUDIO_FRAME_CAPACITY  (CPC_AUDIO_SAMPLES_FRAME * 4)

typedef void (*CpcAudioSink)(void *userdata, const s16 *samples,
                             int frames, int sample_rate);

typedef enum {
    CPC_BP_ANY,
    CPC_BP_RAM,
    CPC_BP_ROM
} CpcBreakpointKind;

typedef enum {
    CPC_BP_SOURCE_USER,
    CPC_BP_SOURCE_DAP,
    CPC_BP_SOURCE_SNAPSHOT,
    CPC_BP_SOURCE_TEMPORARY
} CpcBreakpointSource;

typedef u32 CpcBreakpointId;

#define CPC_BREAKPOINT_INVALID_ID 0
#define CPC_BREAKPOINT_ADDRESS_MAP_SIZE (0x10000 / 8)

typedef struct {
    CpcBreakpointId id;
    u16 address;
    u16 bank;
    u8 kind;
    u8 source;
    bool armed;
} CpcBreakpoint;

typedef struct {
    CpcBreakpoint *items;
    size_t count;
    size_t capacity;
    CpcBreakpointId next_id;
    u8 address_map[CPC_BREAKPOINT_ADDRESS_MAP_SIZE];
} CpcBreakpointManager;

typedef struct CPC {
    CpcModel   model;
    Z80        cpu;
    Z80Bus     bus;
    Mem        mem;
    GateArray  ga;
    CRTC       crtc;
    CrtcType   crtc_type;     /* configured type, or AUTO for model default */
    PPI        ppi;
    PSG        psg;
    Keyboard   kbd;
    Display    display;
    SDL_AudioStream *audio_stream;
    Disk       drive[2];    /* drive[0]=A, drive[1]=B */
    FDC        fdc;
    bool       mx4;           /* MX4 expansion bus (all extension I/O gated on this) */
    V9990      v9990;         /* PowerGraph V9990 at &FF60-&FF6F */
    CpcVideoSource video_source;
    bool       net4cpc;       /* Net4CPC W5100S Ethernet add-on present */
    bool       rtc;           /* Real-time clock add-on present */
    RTC        rtc_chip;
    bool       symbiface_ide;   /* SYMBiFACE II / Cyboard IDE add-on present */
    IDE        ide_chip;
    bool       symbiface_mouse; /* SYMBiFACE II / Cyboard PS/2 mouse present */
    Mouse      mouse;
    bool       amx_mouse;      /* AMX mouse on the joystick port (Fallback Input) */
    Amx        amx;
    bool       m4;             /* M4 board hardware present */
    M4         m4_card;
    bool       symbnet;        /* 1984 emulator synthetic SymbOS network port */
    SymbNet    symbnet_card;
    bool       albireo;        /* Albireo / dual-CH376 card present       */
    bool       albireo_mouse;  /* Populate the second chip + accept HID   */
    CH376      ch376;          /* Left chip  @ 0xFE80/81 — storage, or HID
                                  mouse when albireo_mouse is true         */
    CH376      ch376_b;        /* Right chip @ 0xFE40/41 — storage in
                                  dual-chip mouse mode                     */
    USIfAC     usifac;         /* USIfAC II RS232 serial @ 0xFBD0/D1       */
    Picotron   picotron;       /* PICOTRON/232/W RS232 + Wi-Fi @ 0xFBD0/D1 */
    Perryfi    perryfi;        /* PerryFi software AT-modem (hijacks USIfAC's
                                  data port when its present flag is set)   */
    Printer    printer;        /* Centronics @ 0xEFxx (Cairo → PDF host sink) */
    Tape       tape;           /* cassette / .cdt image */
    RealTape   real_tape;      /* host audio cassette deck, Tinker-gated */
    Asic       asic;           /* CPC Plus enhanced gate array */
    bool       asic_locked;    /* CPC Plus ASIC register-access lock */
    u8         asic_lock_pos;
    /* PSG + cassette audio generated inside the Z80 step loop at audio rate.
     * This preserves AY volume-register sample players: writes affect only
     * the samples after the corresponding CPU cycles have elapsed. */
    s16        audio_frame[CPC_AUDIO_FRAME_CAPACITY * 2];
    int        audio_frame_pos;
    int        audio_sample_cycles;
    CpcAudioSink audio_sink;
    void      *audio_sink_user;

    /* Timing */
    int  cpu_clk_hz;      /* 4 MHz */
    int  cycles_per_frame;
    int  cycle_debt;      /* leftover cycles from previous frame */

    /* Fallback palette flush: armed only while the palette dirty flag
     * (0xB7F7 on the 6128, 0xB1FC on the 464) was last written by the
     * firmware itself (0xFF from code in the enabled lower ROM). */
    bool fw_palette_armed_6128;
    bool fw_palette_armed_464;
    int  crtc_cycle_acc;  /* accumulated cycles for CRTC tick (4-cycle alignment) */

    /* Render beam position. The CRTC generates sync pulses, but the monitor
     * free-runs between them; demos with R2/R3 rupture tricks depend on that
     * distinction. raster_y is the monitor scanline, while monitor_hpos is an
     * 8.8 fixed-point horizontal monitor position in CRTC character clocks. */
    int  raster_x;
    int  raster_y;
    int  monitor_vline;
    int  monitor_hpos;
    int  monitor_hsync;
    int  monitor_free_hsync;
    int  monitor_hsync_duration;
    int  monitor_min_hsync;
    int  monitor_max_hsync;
    int  monitor_hs_peak_pos;
    int  monitor_hs_start_pos;
    int  monitor_hs_end_pos;
    int  monitor_hs_peak_to_start;
    int  monitor_hs_start_to_peak;
    int  monitor_hs_end_to_peak;
    int  monitor_hs_peak_to_end;
    bool monitor_had_peak;
    bool monitor_in_hsync;
    bool monitor_frame_completed;
    bool prev_hsync;
    bool prev_vsync;
    bool ga_irq_asserted;

    /* Pre-tick snapshot of CRTC state used by the per-char-clock render
     * loop. Lives in the struct (rather than as cpc_frame() locals) so
     * the Z80 bus tick hook can run a partial CRTC advance in the
     * middle of an IO instruction and the next chunk resumes from the
     * state the previous chunk left here. Updated after each CRTC tick. */
    u16  crtc_pre_ma;
    u16  crtc_pre_hcc;
    u16  crtc_pre_vcc;
    u8   crtc_pre_ra;
    bool crtc_pre_de;

    /* Cycles advanced via Z80Bus::tick mid-step; reset to 0 before each
     * z80_step. Subtracted from the instruction's total in cpc_frame()
     * so the post-IO chunk doesn't double-advance the bus. */
    int  bus_ticked_in_step;

    /* Debugger */
    bool paused;
    bool step_once;
    CpcBreakpointManager breakpoint_manager;
    bool snapshot_breakpoints; /* arm execution breakpoints imported from SNA */
    RemuDebug remu_debug;
} CPC;

extern int cpc_trace_io;      /* set to 1 to log CRTC/GA writes to stderr */
extern int cpc_trace_palette; /* set to 1 to log palette buffer state when B7F7=0xFF */
extern int m4_trace;          /* set to 1 to log M4 commands, responses, NMI state */
extern int cpc_trace_input;   /* set to 1 to log keyboard row 9 (joystick) scans */
extern int cpc_frame_count;   /* incremented by cpc_frame(); used by trace helpers */

/* Master debug enable, set from cfg->debug by main.c at startup. When 0
 * (default), dbg_getenv() returns NULL for every call, so every debug
 * site that uses it short-circuits. Non-debug env vars (ONE_K_CC_TABLES,
 * ONE_K_FAKE_RTC*, ONE_K_AUTOSTART_FRAMES, ONE_K_PASTE_GAP) continue to
 * call getenv() directly and are unaffected. */
extern int g_debug_enabled;
static inline const char *dbg_getenv(const char *name) {
    return g_debug_enabled ? getenv(name) : NULL;
}

/* Video capture (GIF89a) — owned by main.c. Returns true if recording
 * is active, regardless of how the call resolved. */
bool videocap_start(const char *path, int gif_width, int gif_fps,
                    bool gif_ffmpeg);    /* false on open failure */
void videocap_stop(void);
bool videocap_active(void);
int  videocap_frame_count(void);

bool audiocap_start(const char *path);
void audiocap_stop(void);
bool audiocap_active(void);
void audiocap_write(const s16 *samples, int frames, int sample_rate);

int  cpc_init(CPC *cpc, CpcModel model, const char *rom_os,
              const char *rom_basic, const char *cartridge, int scale);
void cpc_set_crtc_type(CPC *cpc, CrtcType type);
int  cpc_set_powergraph_v9990(CPC *cpc, bool enabled);
void cpc_set_video_source(CPC *cpc, CpcVideoSource source);
bool cpc_video_output_is_powergraph(const CPC *cpc);
const char *cpc_video_source_name(CpcVideoSource source);
void cpc_reset(CPC *cpc);
void cpc_destroy(CPC *cpc);
void cpc_set_audio_sink(CPC *cpc, CpcAudioSink sink, void *userdata);
CpcBreakpointId cpc_breakpoint_add(CPC *cpc, u16 addr,
                                   CpcBreakpointKind kind, u16 bank,
                                   CpcBreakpointSource source);
void cpc_breakpoint_clear(CPC *cpc, CpcBreakpointId id);
void cpc_breakpoint_clear_source(CPC *cpc, CpcBreakpointSource source);
void cpc_breakpoint_set_armed(CPC *cpc, CpcBreakpointId id, bool armed);
void cpc_set_snapshot_breakpoints(CPC *cpc, bool enabled);
size_t cpc_breakpoint_count(const CPC *cpc);
const CpcBreakpoint *cpc_breakpoint_at(const CPC *cpc, size_t index);
const CpcBreakpoint *cpc_breakpoint_get(const CPC *cpc, CpcBreakpointId id);
CpcBreakpointId cpc_breakpoint_match(const CPC *cpc, u16 addr,
                                     CpcBreakpointId exclude_id);
void cpc_breakpoints_destroy(CPC *cpc);
/* Run until the monitor completes one video frame. Returns the number of
 * emulated CPU cycles consumed, or zero while paused. CRTC programs can make
 * a frame shorter or longer than the nominal 80,000 cycles, so frontends must
 * pace from this value rather than assuming every frame lasts exactly 20 ms. */
int cpc_frame(CPC *cpc);

/* Convert emulated CPU cycles to host nanoseconds. Invalid/paused values use
 * the nominal 50 Hz period so frontend event loops remain responsive. */
uint64_t cpc_cycles_to_ns(const CPC *cpc, int cycles);
void cpc_key_event(CPC *cpc, SDL_Scancode sc, bool pressed);
