/* The SDL2 platform (mdrt/platform_sdl2.h). The game thread hands each picture over through a
 * mutex and queues its sound itself; the main thread draws, handles the keys, the window and the
 * menu, keeps the settings, and starts and stops the game (a reset, a new ROM). */
#include <SDL2/SDL.h>
#ifdef __SWITCH__
#include <switch.h>
#include <malloc.h>
#include "switch_saltynx.h"
#include "switch_clock.h"
#include "switch_gles.h"
typedef swgl_renderer sdl_ren;
typedef swgl_texture sdl_tex;
#else
typedef SDL_Renderer sdl_ren;
typedef SDL_Texture sdl_tex;
#endif
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(d) _mkdir(d)
#define get_cwd _getcwd
#define SEP '\\'
#else
#include <unistd.h>
#define make_dir(d) mkdir(d, 0777)
#define get_cwd getcwd
#define SEP '/'
#endif
#include "mdrt/capture.h"
#include "mdrt/look.h"
#include "mdrt/menu.h"
#include "mdrt/net_udp.h"
#include "mdrt/platform_sdl2.h"
#include "mdrt/png.h"
#include "mdrt/settings.h"
#include "mdrt/upscale.h"
#include "mdrt/view.h"

#ifdef __SWITCH__
/* the app cores (0-2); core 3 is the system's, even when a title override lets us see it */
static u32 switch_app_mask(void)
{
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        u32 app = (u32)mask & 0x7u;
        if (app) return app;
        return (u32)mask;
    }
    return 0x7u;
}

static void switch_pin_current(int core)
{
    u32 mask = switch_app_mask();
    if (mask & (1u << core)) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    else svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, mask);
}

#endif

/* ---- the keys: what each does, its setting and its default ------------------------------------ */

/* the controls on the function keys, in the keyboard's groups of four: the sound and rewind;
 * time (pause, fast-forward, slow motion, a frame); captures (F9 free: the replay, recording, a
 * screenshot). States and full screen are the menu's (and Alt+Enter). A control's key may have
 * Shift, Ctrl or Alt. */
enum { K_MUTE, K_VOL_DOWN, K_VOL_UP, K_REWIND, K_PAUSE, K_FAST, K_SLOW, K_STEP, K_REPLAY, K_RECORD, K_SHOT, K_MENU, K_COUNT };
static const char *const key_setting[K_COUNT][3] = {
    { "key.mute", "F1", "Mute" }, { "key.volume_down", "F2", "Volume down" }, { "key.volume_up", "F3", "Volume up" },
    { "key.rewind", "F4", "Rewind (held)" }, { "key.pause", "F5", "Pause" },
    { "key.fast_forward", "F6", "Fast-forward (held)" }, { "key.slow_motion", "F7", "Slow motion" },
    { "key.frame_step", "F8", "A frame, while paused" }, { "key.save_replay", "F10", "Save the replay" },
    { "key.record", "F11", "Record (again: stop)" }, { "key.screenshot", "F12", "Screenshot" },
    { "key.menu", "Escape", "Menu" },
};
/* the system controls' controller buttons (on the Switch: Player 1's controller; empty: none) */
static const char *const cctrl_setting[K_COUNT] = {
    "controller.mute", "controller.volume_down", "controller.volume_up", "controller.rewind", "controller.pause",
    "controller.fast_forward", "controller.slow_motion", "controller.frame_step", "controller.save_replay",
    "controller.record", "controller.screenshot", "controller.menu",
};
#ifdef __SWITCH__
static const char *const cctrl_default[K_COUNT] = {
    "", "", "", "leftshoulder", "", "rightshoulder", "", "", "", "", "", "back",
};
#else
static const char *const cctrl_default[K_COUNT] = { "", "", "", "", "", "", "", "", "", "", "", "" };
#endif
enum { BUTTONS = 12 };
static const char *const button_name[BUTTONS] = { "up", "down", "left", "right", "a", "b", "c", "start", "x", "y", "z", "mode" };
#ifndef __SWITCH__
static const char *const button_label[BUTTONS] = { "up", "down", "left", "right", "A", "B", "C", "Start", "X", "Y", "Z", "Mode" };
#endif
static const uint16_t button_bit[BUTTONS] = { MDRT_PAD_UP, MDRT_PAD_DOWN, MDRT_PAD_LEFT, MDRT_PAD_RIGHT, MDRT_PAD_A, MDRT_PAD_B,
                                              MDRT_PAD_C, MDRT_PAD_START, MDRT_PAD_X, MDRT_PAD_Y, MDRT_PAD_Z, MDRT_PAD_MODE };
static const char *const button_default[MDRT_PADS][BUTTONS] = {
    { "Up", "Down", "Left", "Right", "Z", "X", "C", "Return", "", "", "", "" },
    { "I", "K", "J", "L", "Q", "W", "E", "Tab", "", "", "", "" },
    { "", "", "", "", "", "", "", "", "", "", "", "" },
    { "", "", "", "", "", "", "", "", "", "", "", "" },
};
/* turbo: A, B or C pressed and let go over and over while the turbo key or button is held */
enum { TURBOS = 3 };
static const char *const turbo_name[TURBOS] = { "turbo_a", "turbo_b", "turbo_c" };
#ifndef __SWITCH__
static const char *const turbo_label[TURBOS] = { "turbo A", "turbo B", "turbo C" };
#endif
static const uint16_t turbo_bit[TURBOS] = { MDRT_PAD_A, MDRT_PAD_B, MDRT_PAD_C };
/* a controller's buttons for the pad's (SDL's names: a b x y start back leftshoulder ...); the d-pad
 * and the left stick are the directions. The last three are turbo. */
enum { CBUTTONS = 11, SLOTS = 8 };
static const char *const cbutton_name[CBUTTONS] = { "a", "b", "c", "start", "x", "y", "z", "mode", "turbo_a", "turbo_b", "turbo_c" };
static const char *const cbutton_label[CBUTTONS] = { "A", "B", "C", "Start", "X", "Y", "Z", "Mode", "Turbo A", "Turbo B", "Turbo C" };
#ifdef __SWITCH__
/* (no 6-button pad on the Switch: L and R stay free) */
static const char *const cbutton_default[CBUTTONS] = { "x", "a", "b", "start", "", "", "", "", "", "", "" };
#else
static const char *const cbutton_default[CBUTTONS] = { "x", "a", "b", "start", "leftshoulder", "y", "rightshoulder", "", "", "", "" };
#endif
static const uint16_t cbutton_bit[CBUTTONS] = { MDRT_PAD_A, MDRT_PAD_B, MDRT_PAD_C, MDRT_PAD_START, MDRT_PAD_X, MDRT_PAD_Y,
                                                MDRT_PAD_Z, MDRT_PAD_MODE, MDRT_PAD_A, MDRT_PAD_B, MDRT_PAD_C };
/* a controller's inputs: SDL's buttons, plus the two trigger axes (Switch: ZL, ZR); -1: none */
enum { CTRL_ZL = SDL_CONTROLLER_BUTTON_MAX, CTRL_ZR, CTRL_NONE = SDL_CONTROLLER_BUTTON_INVALID };
static int cin_from_name(const char *v)
{
    if (!v || !*v) return CTRL_NONE;
    if (!strcmp(v, "lefttrigger")) return CTRL_ZL;
    if (!strcmp(v, "righttrigger")) return CTRL_ZR;
    return SDL_GameControllerGetButtonFromString(v);
}
static const char *cin_name(int in)
{
    if (in == CTRL_ZL) return "lefttrigger";
    if (in == CTRL_ZR) return "righttrigger";
    if (in == CTRL_NONE) return "";
    return SDL_GameControllerGetStringForButton((SDL_GameControllerButton)in);
}
static int cin_trigger(int in) { return in == CTRL_ZL || in == CTRL_ZR; }
/* the input held on a controller (a trigger's axis past half) */
static int cin_held(SDL_GameController *c, int in)
{
    if (!c || in == CTRL_NONE) return 0;
    if (in == CTRL_ZL) return SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16384;
    if (in == CTRL_ZR) return SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16384;
    return SDL_GameControllerGetButton(c, (SDL_GameControllerButton)in) != 0;
}
/* an input's name in the menu: the Switch's own labels there, SDL's elsewhere */
static const char *cin_label(int in)
{
#ifdef __SWITCH__
    switch (in) {
    case SDL_CONTROLLER_BUTTON_A: return "B";         /* (SDL's A is the Switch's bottom button) */
    case SDL_CONTROLLER_BUTTON_B: return "A";         /* (SDL's B is the Switch's right button) */
    case SDL_CONTROLLER_BUTTON_X: return "Y";         /* (SDL's X is the Switch's left button) */
    case SDL_CONTROLLER_BUTTON_Y: return "X";         /* (SDL's Y is the Switch's top button) */
    case SDL_CONTROLLER_BUTTON_BACK: return "-";
    case SDL_CONTROLLER_BUTTON_START: return "+";
    case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "L3";
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "R3";
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "L";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "R";
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return "D-pad right";
    case CTRL_ZL: return "ZL";
    case CTRL_ZR: return "ZR";
    case CTRL_NONE: return "none";
    default: break;
    }
    return "?";
#else
    return in == CTRL_NONE ? "none" : cin_name(in);
#endif
}
static const char *const adaptor_label[2] = { "two pads", "EA 4 Way Play" };
static const char *const adaptor_name[2] = { "none", "ea4way" };
static const int turbo_rates[6] = { 5, 8, 10, 12, 15, 20 };
static const char *const turbo_rate_label[6] = { "5/s", "8/s", "10/s", "12/s", "15/s", "20/s" };
static const char *const scale_name[3] = { "sharp", "integer", "fit" };
static const char *const aspect_name[2] = { "square", "4:3" };
static const char *const aspect_label[2] = { "square", "4:3" };
#ifdef __SWITCH__
static const char *const widescreen_name[2] = { "off", "16:9" };
static const char *const widescreen_label[2] = { "Off", "16:9" };
#endif
static const char *const off_on[2] = { "off", "on" };
/* the colours' levels (mdrt_vdp_rgb's curves), and the looks (mdrt/look.h) */
static const char *const colours_name[3] = { "standard", "full", "console" };
static const char *const colours_label[3] = { "standard", "full range", "console" };
static const int colours_curve[3] = { MDRT_RGB_GPGX, MDRT_RGB_LINEAR, MDRT_RGB_CONSOLE };
/* 9-bit VDP colour (3 bits each) to ARGB for each curve, and each curve's level to another's */
static uint32_t colour_lut[3][512];
static uint8_t colour_conv[3][3][256];
static void colour_tables_init(void)
{
    uint8_t levels[3][8];
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 512; i++) {
            uint16_t v = (uint16_t)(((i & 7) << 1) | (((i >> 3) & 7) << 5) | (((i >> 6) & 7) << 9));
            colour_lut[c][i] = 0xFF000000u | mdrt_vdp_rgb(v, c);
        }
        for (int l = 0; l < 8; l++)
            levels[c][l] = (uint8_t)(mdrt_vdp_rgb((uint16_t)((l << 1) | (l << 5) | (l << 9)), c) >> 16);
    }
    for (int o = 0; o < 3; o++)
        for (int n = 0; n < 3; n++) {
            for (int v = 0; v < 256; v++) colour_conv[o][n][v] = (uint8_t)v;
            for (int l = 0; l < 8; l++) colour_conv[o][n][levels[o][l]] = levels[n][l];
        }
}
static const char *const blend_name[MDRT_BLEND_COUNT] = { "off", "dither", "soft" };
static const char *const blend_label[MDRT_BLEND_COUNT] = { "off", "dithering", "everything" };
static const char *const scanlines_name[MDRT_SCANLINES_COUNT] = { "off", "light", "medium", "heavy" };
static const char *const mask_name[MDRT_MASK_COUNT] = { "off", "aperture", "slot", "dot" };
static const char *const mask_label[MDRT_MASK_COUNT] = { "off", "aperture grille", "slot mask", "shadow mask" };
static const char *const chip_name[2] = { "YM2612", "YM3438" };
static const struct { const char *name; Uint16 mod; } key_mods[3] = { { "Shift+", KMOD_SHIFT }, { "Ctrl+", KMOD_CTRL }, { "Alt+", KMOD_ALT } };
/* captures: the replay's seconds, a GIF's size */
static const int replay_secs[5] = { 0, 10, 20, 30, 60 };
static const char *const replay_label[5] = { "off", "10 s", "20 s", "30 s", "60 s" };
static const char *const gif_scale_label[3] = { "1x", "2x", "3x" };
static const int fast_speeds[6] = { 2, 3, 4, 6, 8, 0 };
static const char *const fast_label[6] = { "2x", "3x", "4x", "6x", "8x", "max" };
enum { NET_HOST, NET_JOIN, NET_BOTH };
static const char *const net_role_name[3] = { "host", "join", "both" };
static const char *const net_role_label[3] = { "host", "join", "both connect" };

#define VOLUME_STEP 10
#define ROM_MAX (16u << 20)                               /* (no cartridge is larger) */

enum { SECTIONS = 16 };                                   /* (the client's lines' sections a page has room for) */
enum { PIC_W = MDRT_VDP_MAX_WIDTH, PIC_H = 240 };        /* (the largest picture: H40 widescreen) */
enum { FPS_W = 64, FPS_H = 10 };                          /* (frames a second: its text, at the picture's resolution) */
enum { SAY_W = PIC_W, SAY_H = 10 };                       /* (a line said at the bottom of the picture) */

/* the menu's pages and items */
enum { PAGE_MAIN, PAGE_VIDEO, PAGE_SOUND, PAGE_OPTIONS, PAGE_KEYS, PAGE_ROM, PAGE_PLAYERS, PAGE_CBUTTONS, PAGE_CSYS, PAGE_SAVE, PAGE_LOAD, PAGE_CAPTURE,
       PAGE_CLIENT, PAGE_PICK, PAGE_NET };
enum { SLOT_COUNT = 8 };                                  /* save slots; 0 is the Autosave (where the last run was, kept on quitting) */
enum { I_RESUME = 1, I_ROM, I_RESET, I_SAVE, I_LOAD, I_VIDEO, I_SOUND, I_OPTIONS, I_KEYS, I_QUIT, I_BACK,
       I_UPSCALE, I_SCALE, I_ASPECT, I_WIDESCREEN, I_FULL, I_VSYNC, I_COLOURS, I_BLEND, I_SCANLINES, I_MASK, I_VOLUME, I_MUTE, I_FM_CORE, I_FM_CHIP, I_FAST, I_UP,
       I_PLAYERS, I_ADAPTOR, I_TURBO, I_DEADZONE, I_CBUTTONS,
       I_CAPTURE, I_CAP_REPLAY, I_CAP_RECORD, I_CAP_SECONDS, I_CAP_GIFSCALE, I_USE, I_FPS, I_CSECTION,
       I_NET, I_NET_ROLE, I_NET_ADDR, I_NET_PORT, I_NET_DELAY, I_NET_START, I_NET_LEAVE, I_NET_NAME, I_NET_HERE, I_NET_ALL,
       I_SLOT = 800,             /* + slot (0 the Autosave, 1-8) */
       I_PLAYER = 900,           /* + player (0-3) */
       I_PAD = 1000,             /* + pad * BUTTONS + button */
       I_CONTROL = 2000,         /* + K_ */
       I_TURBOKEY = 2500,        /* + pad * TURBOS + turbo */
       I_CBUTTON = 3000,         /* + a controller button (cbutton_*) */
       I_CCTRL = 3200,           /* + K_*: a system control's controller button */
       I_CSYSTEM = 3400,         /* (the system controls' page) */
       I_CPAGE = 3500,           /* + a page of the client's options */
       I_COPTION = 4000,         /* + one of the client's options */
       I_CBROWSE = 6000,         /* + a browsed option of the client's: its browse line */
       I_ENTRY = 10000 };        /* + a directory entry's index */

/* a client's choice standing for numbers: its page's labels, its own then the custom one's, when
 * it has one (a number none of its choices stands for) */
struct custom {
    const char **labels;
    int has, number;
    char label[48];
};

/* Frame timing log (general.frame_log): kept in RAM and written to frame_log.txt when the menu
 * opens and on exit. Times are microseconds. */
enum { PERF_SECS = 600, PERF_EVENTS = 2048, PERF_WBINS = 11, PERF_GBINS = 8 };
#define PERF_UNSET 0xFFFFFFFFu
typedef struct {
    uint32_t sec;
    uint32_t frames, draws, full, nf;
    uint16_t pic_w, pic_h;
    uint64_t emu_sum, work_sum, copy_sum, dispwait_sum, pace_sum, interval_sum, tail_sum;
    uint64_t prep_sum, swap_sum, draw_sum, gap_sum;
    uint64_t wake_sum, pre_sum, lock_sum, up_sum, comp_sum, post_sum;
    uint64_t c_clr_sum, c_pre_sum, c_copy_sum, c_tube_sum, c_fps_sum, c_say_sum;
    uint32_t emu_max, work_max, copy_max, dispwait_max, pace_max, interval_max, tail_max, late_max;
    uint32_t prep_max, swap_max, draw_max, gap_max;
    uint32_t wake_max, pre_max, lock_max, up_max, comp_max, post_max;
    uint32_t over_work, gap_185, gap_25, gap_333;
    uint32_t work_hist[PERF_WBINS], gap_hist[PERF_GBINS];
    char ctx[48];
} perf_sec;
typedef struct {
    uint64_t frames, draws, events;
    uint32_t full, nf;
    uint64_t emu_sum, work_sum, copy_sum, dispwait_sum, pace_sum, interval_sum, tail_sum;
    uint64_t prep_sum, swap_sum, draw_sum, gap_sum;
    uint64_t wake_sum, pre_sum, lock_sum, up_sum, comp_sum, post_sum;
    uint64_t c_clr_sum, c_pre_sum, c_copy_sum, c_tube_sum, c_fps_sum, c_say_sum;
    uint32_t emu_max, work_max, copy_max, dispwait_max, pace_max, interval_max, tail_max, late_max;
    uint32_t prep_max, swap_max, draw_max, gap_max;
    uint32_t wake_max, pre_max, lock_max, up_max, comp_max, post_max;
    uint32_t over_work, gap_185, gap_25, gap_333;
    uint32_t work_hist[PERF_WBINS], gap_hist[PERF_GBINS];
} perf_totals;
typedef struct {
    uint64_t t_ms;
    uint32_t sec, frame;
    char kind;                  /* 'G' game frame, 'W' window draw */
    uint16_t pic_w, pic_h;
    uint32_t emu_us, work_us, copy_us, dispwait_us, pace_us, late_us, interval_us, tail_us;
    uint32_t gap_us, prep_us, swap_us, draw_us;
    char ctx[48];
} perf_event;
typedef struct perf_log {
    SDL_mutex *lock;
    uint64_t freq, t0;
    perf_sec secs[PERF_SECS];
    uint8_t used[PERF_SECS];
    perf_totals tot;
    perf_event events[PERF_EVENTS];
    uint32_t ev_head, ev_count;
    perf_sec game_acc, win_acc;     /* game thread's and window thread's current seconds */
    char last_ctx[48];
    /* game thread's timing state */
    uint64_t prev_game_ret, game_frame_no;
    int have_game_prev;
    uint64_t cur_present_start, cur_present_end;
    uint32_t cur_copy_us, cur_dispwait_us, cur_present_total_us;
    int cur_present_valid;
    /* window thread's timing state */
    uint64_t prev_win_start;
    int have_win_prev;
    uint64_t handoff_ts, win_draw_end;
    int have_handoff;
    uint32_t win_pre_us, win_post_us;
    uint32_t win_c_clr_us, win_c_pre_us, win_c_copy_us, win_c_tube_us, win_c_fps_us, win_c_say_us;
    uint32_t full_seq, nf_seq, last_full_seq, last_nf_seq;
    uint16_t last_pic_w, last_pic_h, last_out_w, last_out_h;
} perf_log;

/* a cached texture for one size: both picture widths keep their own, so a width change
 * during play does not make GL resources again */
#define TEX_CACHE_SLOTS 4
typedef struct tex_cache_entry { sdl_tex *tex; int w, h; } tex_cache_entry;
typedef struct tube_cache_entry { sdl_tex *tex; int w, h, cols, lines, scan, mask; } tube_cache_entry;

typedef struct sdl {
    SDL_Window *win;
    sdl_ren *ren;
    sdl_tex *tex;               /* the picture */
    tex_cache_entry pre_cache[TEX_CACHE_SLOTS];   /* sharp scaling's enlarged copies */
    tex_cache_entry screen_cache[1];             /* the whole window composed offscreen, for one blit to the screen */
    int targets;
    SDL_AudioDeviceID dev;
    uint32_t rate;
    int queue_frames;           /* sound queued before the next frame goes (the latency) */
    SDL_atomic_t fast_speed;    /* fast-forward's times the speed (0: as fast as it goes) */
    SDL_mutex *lock;
    uint32_t picture[PIC_W * PIC_H];   /* w x h, pitch w */
    int width, height, fresh, redraw;
    SDL_atomic_t curve;         /* the colours' levels: mdrt_vdp_rgb's curve */
    SDL_atomic_t buttons[MDRT_PADS], quit, stop, paused, in_menu, done;
    SDL_atomic_t saves, loads, rewind;      /* presses of the state keys since the game last asked; held */
    SDL_atomic_t fast, slow, step, volume, mute;
    SDL_atomic_t fm_want;       /* 1 + the FM core's index x 2 + the model: for the game thread to make */
    SDL_GameController *ctrl[SLOTS];   /* the controllers, each in the slot it was given when plugged in */
    const mdrt_sdl_options *o;
    mdrt_config *cfg;
    mdrt *m;
    SDL_Thread *thread;
    mdrt_game_fn game;
    void *user;
    uint64_t next_tick;         /* pacing by the clock */
    unsigned waits, queued;
    int16_t *loud;              /* the frame's sound at the volume */
    /* netplay (o->net): a session going on (until it ends, the window's thread clears it), the game
     * thread's word that it ended, and its line for the title (s->lock); the sound stretched */
    SDL_atomic_t session, net_over, net_leave, net_reset;
    char net_line[200];
    char net_note[96];          /* the game thread's word on a session's state (saved, loaded, refused), for the window to say */
    uint32_t net_loaded;        /* (the game thread's) the frame the session last loaded a state at */
    mdrt_net *net;              /* the session (the client's from its command line, or the menu's: owned) */
    mdrt_udp *net_udp;
    int net_owned;
    int net_sram;               /* this console powered on in a session: its save RAM the session's, never written to the file */
    int net_role, net_port, net_delay;   /* the Online page's, kept in the settings */
    int net_here, net_all;      /* the Online page's players at this machine, and in all (a host's) */
    uint64_t net_idle;          /* the game thread's time in mdrt_idle since its last frame (performance counts) */
    char net_addr[96];
    char net_name[MDRT_NET_NAME + 1];   /* the player's, for the other to see */
    /* a line said over the bottom of the game's picture for a while (netplay: who joined, who left) */
    char say[64];
    uint32_t say_until;
    int say_drawn;
    sdl_tex *say_tex;
    uint32_t say_px[SAY_W * SAY_H];
    uint32_t net_shown;
    int16_t *stretched;
    size_t stretched_cap;
    size_t loud_cap;
    /* the main thread's */
    mdrt_settings *set;
    const char *set_path;
    uint32_t set_saved;         /* SDL_GetTicks of the last write */
    SDL_Scancode key[K_COUNT], button_key[MDRT_PADS][BUTTONS], turbo_key[MDRT_PADS][TURBOS];
    Uint16 key_mod[K_COUNT];    /* a control's Shift, Ctrl or Alt (0: none) */
    uint8_t down[SDL_NUM_SCANCODES];
    uint16_t pad_ignore[MDRT_PADS];   /* controller buttons held when the menu closed, until let go */
    int adaptor;                /* MDRT_ADAPTOR_* in the ports (the game looks at power on) */
    int player_ctrl[MDRT_PADS]; /* each player's controller slot + 1 (0: none) */
    int cbutton[CBUTTONS], ctrl_key[K_COUNT];   /* (a controller input: SDL button, CTRL_ZL/ZR, or none) */
    int turbo_rate, dead_zone;  /* turbo presses a second; the stick's dead zone, in % */
    char ctrl_label[SLOTS + 1][64];
    const char *ctrl_choice[SLOTS + 1];
    char sram_file[1024];     /* this game's save RAM file ("": none): sram_file, else sram_path */
    /* save slots and the Autosave (states/slotN.state with slotN.png; states/autosave.state) */
    char req_path[1100], game_path[1100];   /* the file the next SAVE / LOAD names (s->lock); the game thread's copy */
    int pending;                /* a save asked for: its slot (0 the Autosave), -1 none */
    uint32_t pending_until;
    long pending_size;          /* its file's size when last seen growing (-1: not there yet) */
    uint32_t *pending_pic;      /* the picture when it was asked for */
    int pending_w, pending_h;
    int slot, quitting;         /* the slot chosen last; quitting once the Autosave is saved */
    uint32_t thumb[PIC_W * PIC_H];  /* the menu's picture of the slot selected (pitch PIC_W) */
    int scale, aspect;
    int vsync;                  /* the frames shown in step with the screen's refresh (no tearing) */
    Uint32 frame_event;         /* present's to the window's thread: a frame is fresh ((Uint32)-1: none) */
    uint32_t last_draw_ms;      /* when a full draw was last presented (the window's) */
    SDL_atomic_t frame_posted;  /* (one at a time) */
    int upscale;                /* MDRT_UPSCALE_: the game's frames through it, before the scaling */
    int colours, blend, scanlines, mask;   /* colours_*; MDRT_BLEND_, _SCANLINES_, _MASK_ */
    uint32_t *frame, *blended, *big, *big_scratch;   /* the frame taken from the game thread; it blended; upscaled; mmpx4x's halfway */
    tube_cache_entry tube_cache[TEX_CACHE_SLOTS]; /* the scanlines and mask over the picture */
    sdl_tex *big_tex;           /* the upscaled frame, big_f times the picture's texture */
    int big_f;
#ifdef __SWITCH__
    sdl_tex *gpu_tex, *gpu_mid; /* GPU upscaler output; MMPX 4x's halfway */
    tex_cache_entry gpu_cache[TEX_CACHE_SLOTS], gpu_mid_cache[TEX_CACHE_SLOTS];
#endif
    const char *upscale_label[MDRT_UPSCALE_COUNT];
    /* captures (mdrt/capture.h): the replay kept and a recording, the game thread's frames into
     * them under cap_lock; clips saved on threads of their own, one at a time */
    SDL_mutex *cap_lock, *save_lock;
    mdrt_capture *cap;
    SDL_atomic_t capturing;     /* the replay on, or a recording */
    int replay, gif_scale;      /* replay_secs' index; a GIF's size - 1 */
    FILE *rec;                  /* the recording's file, */
    char rec_path[1100];
    uint32_t rec_since, status_at;
    struct clip_save *clips[4]; /* clips being saved */
    int *opt_values;            /* the client's options (mdrt_sdl_options.options): a choice's index or a number
                                 * (a choice standing for a number: the number) */
    struct custom *opt_custom;  /* each option's custom number (a choice standing for a number) */
    int *sess_values;           /* in a session: the values its game plays by (options_session) */
    int cpage;                  /* the page of them shown (mdrt_sdl_options.pages) */
    /* the client's lines under a page in sections (options_text: \f before each), a section shown
     * at a time: their titles (a choice's), how many, the one shown on each page */
    char sec_title[SECTIONS][48];
    const char *sec_name[SECTIONS];
    int nsec, sec[SECTIONS];
    /* frames a second at the picture's top right (Options): the frames the game made (present's
     * count), and the window's thread's reckoning of them */
    int show_fps;
    int frame_log;              /* general.frame_log: write frame timing on menu and exit */
    int perf_pending;           /* flush frame_log.txt when the game is parked */
    SDL_atomic_t perf_parked;   /* the game thread is waiting in the menu or paused */
    perf_log *plog;
    SDL_atomic_t frames_made;
    uint32_t fps_since;
    int fps_frames, fps_tenths;
    sdl_tex *fps_tex;
    uint32_t fps_px[FPS_W * FPS_H];
    char title[200];
    uint32_t notice_until;
    uint8_t *rom;               /* the game's ROM (given to the client by rom_use) */
    size_t rom_size;
    char rom_name[1024];        /* its path, as the settings keep it */
    /* the menu */
    mdrt_menu menu;
    int menu_open, page, confirm, binding, capture;   /* (capture: the Switch button pressed for the confirm step) */
    int trig[2];                /* (Switch: ZL and ZR's last state, for their presses) */
    int text_editing;           /* (Switch: the field whose software keyboard is open, or -1) */
    uint32_t menu_px[PIC_W * PIC_H];
    char dir[1024];             /* the ROM page's directory */
    int pick;                   /* the client's option the browser finds a choice for (PAGE_PICK) */
    char pick_dir[1024];        /* its directory */
    char **entries;             /* its folders (ending in the separator) and ROM files */
    int nentries;
    const char *core_label[8];
    int ncores;
#ifdef __SWITCH__
    /* our own 48 kHz audio output (SDL's Switch audio queue runs at the wrong rate) */
    SDL_atomic_t sw_audio_on, sw_audio_quit;
    SDL_Thread *sw_audio_thread;
    SDL_mutex *sw_audio_lock;
    int16_t *sw_audio_ring;
    Uint32 sw_audio_read, sw_audio_write, sw_audio_count, sw_audio_prefill;
    /* the screen's 60 Hz with vsync on: one game frame for each refresh, and its sound */
    SDL_atomic_t vsync_on;                 /* (the window's thread's video.vsync, for the game thread) */
    int widescreen;                        /* (the window's thread's) video.widescreen: 1 is on */
    SDL_atomic_t wide_want;                /* (the window's thread's) extra columns for the game thread */
    SDL_atomic_t present_seq, present_done; /* (a frame handed to the window's thread; it showed it) */
    SDL_mutex *present_lock;
    SDL_cond *present_cond;
    int warm;                              /* the picture-cache textures for both widths are to be made */
    uint64_t frame_start;                  /* (the game thread) when the last frame began (performance counts) */
    int16_t *sw_resampled;                 /* the frame's sound squeezed for 60 Hz, for the ring */
    size_t sw_resampled_cap;
    uint64_t sw_res_pos;                   /* (Q32 input samples) the resampler's place in the next frame's sound */
    int16_t sw_res_prev[2];                /* its last input sample (left, right) */
    int sw_res_on;
#endif
} sdl;

/* ---- frame timing log (general.frame_log) ---------------------------------------------------- */

static uint32_t perf_us(const perf_log *p, uint64_t a, uint64_t b)
{
    if (!p || !p->freq || b <= a) return 0;
    return (uint32_t)(((b - a) * 1000000ull) / p->freq);
}

static uint64_t perf_elapsed_us(const perf_log *p, uint64_t now)
{
    if (!p || !p->freq || now <= p->t0) return 0;
    return ((now - p->t0) * 1000000ull) / p->freq;
}

static uint32_t perf_second(const perf_log *p, uint64_t now)
{
    return (uint32_t)(perf_elapsed_us(p, now) / 1000000ull);
}

static void perf_context(sdl *s, char *out, size_t size)
{
    if (!out || !size) return;
    const char *c = s->o->frame_context ? s->o->frame_context(s->user) : NULL;
    if (!c) c = "";
    size_t i = 0;
    for (; c[i] && i + 1 < size; i++) {
        char ch = c[i];
        out[i] = (ch == ',' || ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch;
    }
    out[i] = 0;
}

static int perf_work_bin(uint32_t us)
{
    if (us < 4000) return 0;
    if (us < 8000) return 1;
    if (us < 12000) return 2;
    if (us < 14000) return 3;
    if (us < 16000) return 4;
    if (us < 17000) return 5;
    if (us < 20000) return 6;
    if (us < 25000) return 7;
    if (us < 33000) return 8;
    if (us < 50000) return 9;
    return 10;
}

static int perf_gap_bin(uint32_t us)
{
    if (us < 15000) return 0;
    if (us < 17000) return 1;
    if (us < 18500) return 2;
    if (us < 20000) return 3;
    if (us < 25000) return 4;
    if (us < 33500) return 5;
    if (us < 50000) return 6;
    return 7;
}

static void perf_push_event(perf_log *p, perf_event *ev)
{
    uint32_t i = p->ev_head;
    p->events[i] = *ev;
    p->ev_head = (i + 1) % PERF_EVENTS;
    if (p->ev_count < PERF_EVENTS) p->ev_count++;
    p->tot.events++;
}

/* merge an accumulator into its second's slot and the lifetime totals; the accumulator is reset */
static void perf_finalize(sdl *s, perf_sec *a, int is_game)
{
    perf_log *p = s->plog;
    if (!p || !a) return;
    if (a->sec == PERF_UNSET || (!a->frames && !a->draws)) {
        memset(a, 0, sizeof *a);
        a->sec = PERF_UNSET;
        return;
    }
    SDL_LockMutex(p->lock);
    if (is_game && a->ctx[0]) snprintf(p->last_ctx, sizeof p->last_ctx, "%s", a->ctx);
    char ctx[48];
    snprintf(ctx, sizeof ctx, "%s", a->ctx[0] ? a->ctx : (is_game ? "" : p->last_ctx));
    uint32_t slot = a->sec % PERF_SECS;
    if (!p->used[slot] || p->secs[slot].sec != a->sec) {
        memset(&p->secs[slot], 0, sizeof p->secs[slot]);
        p->secs[slot].sec = a->sec;
        p->used[slot] = 1;
    }
    perf_sec *b = &p->secs[slot];
    if (ctx[0] && !b->ctx[0]) snprintf(b->ctx, sizeof b->ctx, "%s", ctx);
    b->frames += a->frames;
    b->draws += a->draws;
    b->full += a->full; p->tot.full += a->full;
    b->nf += a->nf; p->tot.nf += a->nf;
    if (a->pic_w) { b->pic_w = a->pic_w; b->pic_h = a->pic_h; }
#define PMERGE(name) do { \
        b->name##_sum += a->name##_sum; \
        if (a->name##_max > b->name##_max) b->name##_max = a->name##_max; \
        p->tot.name##_sum += a->name##_sum; \
        if (a->name##_max > p->tot.name##_max) p->tot.name##_max = a->name##_max; \
    } while (0)
    PMERGE(emu); PMERGE(work); PMERGE(copy); PMERGE(dispwait); PMERGE(pace);
    PMERGE(interval); PMERGE(tail); PMERGE(prep); PMERGE(swap); PMERGE(draw); PMERGE(gap);
    PMERGE(wake); PMERGE(pre); PMERGE(lock); PMERGE(up); PMERGE(comp); PMERGE(post);
#undef PMERGE
#define PMERGE_C2(name) do { b->name##_sum += a->name##_sum; p->tot.name##_sum += a->name##_sum; } while (0)
    PMERGE_C2(c_clr); PMERGE_C2(c_pre); PMERGE_C2(c_copy); PMERGE_C2(c_tube); PMERGE_C2(c_fps); PMERGE_C2(c_say);
#undef PMERGE_C2
#define PMERGE_C(name) do { b->name += a->name; p->tot.name += a->name; } while (0)
    PMERGE_C(over_work); PMERGE_C(gap_185); PMERGE_C(gap_25); PMERGE_C(gap_333);
#undef PMERGE_C
    for (int i = 0; i < PERF_WBINS; i++) { b->work_hist[i] += a->work_hist[i]; p->tot.work_hist[i] += a->work_hist[i]; }
    for (int i = 0; i < PERF_GBINS; i++) { b->gap_hist[i] += a->gap_hist[i]; p->tot.gap_hist[i] += a->gap_hist[i]; }
    if (a->late_max > b->late_max) b->late_max = a->late_max;
    if (a->late_max > p->tot.late_max) p->tot.late_max = a->late_max;
    p->tot.frames += a->frames;
    p->tot.draws += a->draws;
    SDL_UnlockMutex(p->lock);
    memset(a, 0, sizeof *a);
    a->sec = PERF_UNSET;
}

static void perf_prepare_game(sdl *s, uint64_t now)
{
    perf_log *p = s->plog;
    uint32_t sec = perf_second(p, now);
    if (p->game_acc.sec == sec) return;
    perf_finalize(s, &p->game_acc, 1);
    p->game_acc.sec = sec;
    perf_context(s, p->game_acc.ctx, sizeof p->game_acc.ctx);
    if (p->game_acc.ctx[0]) {
        SDL_LockMutex(p->lock);
        snprintf(p->last_ctx, sizeof p->last_ctx, "%s", p->game_acc.ctx);
        SDL_UnlockMutex(p->lock);
    }
}

/* one game frame finished on the game thread: entry was the frame_wait start, end its return */
static void perf_record_game_frame(sdl *s, uint64_t entry, uint64_t end, uint32_t budget_us)
{
    perf_log *p = s->plog;
    if (!p) return;
    perf_prepare_game(s, end);
    perf_sec *a = &p->game_acc;
    a->frames++;
    uint32_t work = 0, interval = 0, late = 0, emu = 0, tail = 0;
    if (p->have_game_prev) {
        work = perf_us(p, p->prev_game_ret, entry);
        interval = perf_us(p, p->prev_game_ret, end);
        if (budget_us && work > budget_us) late = work - budget_us;
        if (p->cur_present_valid) {
            emu = perf_us(p, p->prev_game_ret, p->cur_present_start);
            if (entry > p->cur_present_end) tail = perf_us(p, p->cur_present_end, entry);
        }
    }
    uint32_t pace = perf_us(p, entry, end);
    uint32_t copy = p->cur_present_valid ? p->cur_copy_us : 0;
    uint32_t dispwait = p->cur_present_valid ? p->cur_dispwait_us : 0;
    uint32_t ptotal = p->cur_present_valid ? p->cur_present_total_us : 0;
    (void)ptotal;
    if (p->have_game_prev) {
        a->emu_sum += emu; if (emu > a->emu_max) a->emu_max = emu;
        a->work_sum += work; if (work > a->work_max) a->work_max = work;
        a->copy_sum += copy; if (copy > a->copy_max) a->copy_max = copy;
        a->dispwait_sum += dispwait; if (dispwait > a->dispwait_max) a->dispwait_max = dispwait;
        a->pace_sum += pace; if (pace > a->pace_max) a->pace_max = pace;
        a->interval_sum += interval; if (interval > a->interval_max) a->interval_max = interval;
        a->tail_sum += tail; if (tail > a->tail_max) a->tail_max = tail;
        if (late > a->late_max) a->late_max = late;
        uint32_t limit = budget_us ? budget_us : 16667u;
        int miss = work > limit;
        if (miss) a->over_work++;
        a->work_hist[perf_work_bin(work)]++;
        if (miss || interval > 18500u) {
            perf_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = 'G';
            ev.t_ms = perf_elapsed_us(p, end) / 1000ull;
            ev.sec = a->sec;
            ev.frame = (uint32_t)p->game_frame_no;
            ev.emu_us = emu; ev.work_us = work; ev.copy_us = copy; ev.dispwait_us = dispwait;
            ev.pace_us = pace; ev.late_us = late; ev.interval_us = interval; ev.tail_us = tail;
            snprintf(ev.ctx, sizeof ev.ctx, "%s", a->ctx);
            SDL_LockMutex(p->lock);
            perf_push_event(p, &ev);
            SDL_UnlockMutex(p->lock);
        }
    }
    p->game_frame_no++;
    p->prev_game_ret = end;
    p->have_game_prev = 1;
    p->cur_present_valid = 0;
}

/* one fresh game frame drawn on the window thread */
static void perf_record_window_frame(sdl *s, uint64_t t0, uint64_t prep_end, uint64_t swap_end,
                                     uint64_t end, int pic_w, int pic_h, int out_w, int out_h,
                                     uint32_t wake_us, uint32_t lock_us, uint32_t up_us, uint32_t comp_us)
{
    perf_log *p = s->plog;
    if (!p) return;
    uint32_t sec = perf_second(p, end);
    if (p->win_acc.sec != sec) {
        perf_finalize(s, &p->win_acc, 0);
        p->win_acc.sec = sec;
    }
    perf_sec *a = &p->win_acc;
    a->draws++;
    a->full += p->full_seq - p->last_full_seq; p->last_full_seq = p->full_seq;
    a->nf += p->nf_seq - p->last_nf_seq; p->last_nf_seq = p->nf_seq;
    if (pic_w > 0 && pic_h > 0) {
        a->pic_w = (uint16_t)pic_w;
        a->pic_h = (uint16_t)pic_h;
        p->last_pic_w = (uint16_t)pic_w;
        p->last_pic_h = (uint16_t)pic_h;
    }
    if (out_w > 0 && out_h > 0) {
        p->last_out_w = (uint16_t)out_w;
        p->last_out_h = (uint16_t)out_h;
    }
    uint32_t prep = perf_us(p, t0, prep_end);
    uint32_t swap = perf_us(p, prep_end, swap_end);
    uint32_t draw = perf_us(p, t0, end);
    uint32_t gap = 0;
    int have = p->have_win_prev;
    if (have) gap = perf_us(p, p->prev_win_start, t0);
    a->prep_sum += prep; if (prep > a->prep_max) a->prep_max = prep;
    a->swap_sum += swap; if (swap > a->swap_max) a->swap_max = swap;
    a->draw_sum += draw; if (draw > a->draw_max) a->draw_max = draw;
    uint32_t wake = wake_us, pre = p->win_pre_us, lock = lock_us, up = up_us, comp = comp_us, post = p->win_post_us;
    a->wake_sum += wake; if (wake > a->wake_max) a->wake_max = wake;
    a->pre_sum += pre; if (pre > a->pre_max) a->pre_max = pre;
    a->lock_sum += lock; if (lock > a->lock_max) a->lock_max = lock;
    a->up_sum += up; if (up > a->up_max) a->up_max = up;
    a->comp_sum += comp; if (comp > a->comp_max) a->comp_max = comp;
    a->post_sum += post; if (post > a->post_max) a->post_max = post;
    a->c_clr_sum += p->win_c_clr_us; a->c_pre_sum += p->win_c_pre_us; a->c_copy_sum += p->win_c_copy_us;
    a->c_tube_sum += p->win_c_tube_us; a->c_fps_sum += p->win_c_fps_us; a->c_say_sum += p->win_c_say_us;
    if (have) {
        a->gap_sum += gap; if (gap > a->gap_max) a->gap_max = gap;
        if (gap > 18500u) a->gap_185++;
        if (gap > 25000u) a->gap_25++;
        if (gap > 33300u) a->gap_333++;
        a->gap_hist[perf_gap_bin(gap)]++;
    }
    if (have && (gap > 18500u || draw > 16667u || swap > 16667u)) {
        perf_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = 'W';
        ev.t_ms = perf_elapsed_us(p, end) / 1000ull;
        ev.sec = a->sec;
        ev.pic_w = a->pic_w; ev.pic_h = a->pic_h;
        ev.gap_us = gap; ev.prep_us = prep; ev.swap_us = swap; ev.draw_us = draw;
        SDL_LockMutex(p->lock);
        snprintf(ev.ctx, sizeof ev.ctx, "%s", p->last_ctx);
        perf_push_event(p, &ev);
        SDL_UnlockMutex(p->lock);
    }
    p->prev_win_start = t0;
    p->have_win_prev = 1;
}

/* pause/menu: finish the current second without counting paused time as a frame */
static void perf_game_pause(sdl *s)
{
    perf_log *p = s->plog;
    if (!p) return;
    perf_finalize(s, &p->game_acc, 1);
    p->have_game_prev = 0;
    p->prev_game_ret = 0;
    p->cur_present_valid = 0;
}

static void perf_window_reset(sdl *s)
{
    perf_log *p = s->plog;
    if (!p) return;
    p->have_win_prev = 0;
    p->prev_win_start = 0;
    p->have_handoff = 0;
    p->win_draw_end = 0;
    p->win_pre_us = p->win_post_us = 0;
    p->win_c_clr_us = p->win_c_pre_us = p->win_c_copy_us = p->win_c_tube_us = p->win_c_fps_us = p->win_c_say_us = 0;
    p->last_full_seq = p->full_seq;
    p->last_nf_seq = p->nf_seq;
}

static void perf_session_reset(sdl *s)
{
    perf_log *p = s->plog;
    if (!p) return;
    p->have_game_prev = 0;
    p->prev_game_ret = 0;
    p->cur_present_valid = 0;
    p->have_win_prev = 0;
    p->prev_win_start = 0;
    p->last_ctx[0] = 0;
}

static void perf_init(sdl *s)
{
    if (!s->frame_log) return;
    perf_log *p = calloc(1, sizeof *p);
    if (!p) { fprintf(stderr, "frame log: out of memory\n"); s->frame_log = 0; return; }
    p->lock = SDL_CreateMutex();
    if (!p->lock) { fprintf(stderr, "frame log: no mutex\n"); free(p); s->frame_log = 0; return; }
    p->freq = SDL_GetPerformanceFrequency();
    if (!p->freq) p->freq = 1;
    p->t0 = SDL_GetPerformanceCounter();
    p->game_acc.sec = PERF_UNSET;
    p->win_acc.sec = PERF_UNSET;
    s->plog = p;
    fprintf(stderr, "frame log: on (frame_log.txt)\n");
}

static double perf_avg_ms(uint64_t sum, uint64_t n) { return n ? (double)sum / 1000.0 / (double)n : 0.0; }
static double perf_ms(uint32_t us) { return (double)us / 1000.0; }

static void perf_write(sdl *s, const char *reason)
{
    perf_log *p = s->plog;
    if (!p) return;
    FILE *f = fopen("frame_log.txt", "wb");
    if (!f) { fprintf(stderr, "frame log: cannot write frame_log.txt\n"); return; }
    SDL_LockMutex(p->lock);
    uint64_t runtime_us = perf_elapsed_us(p, SDL_GetPerformanceCounter());
    fprintf(f, "GunstarsNX frame timing log\n");
    fprintf(f, "reason=%s runtime_s=%.3f\n", reason, (double)runtime_us / 1000000.0);
    fprintf(f, "times are milliseconds on the CPU side; swap does not include the GPU finishing\n");
    fprintf(f, "work=game frame work (emulation+present+audio); emu=before present; copy=pixel copy; "
               "dispwait=game waiting for window draw/swap; pace=frame_wait; interval=frame start gap; "
               "tail=after present; prep=window before swap; swap=ren_present call; draw=window total\n");
    fprintf(f, "over_work=work over frame budget; gap=gap between fresh game pictures >18.5/25/33.3 ms counts\n");
    fprintf(f, "config: video.widescreen=%s video.vsync=%s video.upscaler=%s video.scale=%s video.aspect=%s "
               "video.colours=%s video.blend=%s video.scanlines=%s video.mask=%s\n",
#ifdef __SWITCH__
            widescreen_name[s->widescreen],
#else
            "n/a",
#endif
            off_on[s->vsync], s->upscale_label[s->upscale] ? s->upscale_label[s->upscale] : "?",
            scale_name[s->scale], aspect_name[s->aspect], colours_name[s->colours], blend_name[s->blend],
            scanlines_name[s->scanlines], mask_name[s->mask]);
    fprintf(f, "config: audio.latency=%d audio.fm_core=%s audio.fm_chip=%s capture=%d replay=%d\n", s->queue_frames,
            mdrt_settings_get(s->set, "audio.fm_core") ? mdrt_settings_get(s->set, "audio.fm_core") : "?",
            mdrt_settings_get(s->set, "audio.fm_chip") ? mdrt_settings_get(s->set, "audio.fm_chip") : "?",
            SDL_AtomicGet(&s->capturing), s->replay);
    int win_w = 0, win_h = 0;
    if (s->win) SDL_GetWindowSize(s->win, &win_w, &win_h);
    fprintf(f, "display: window=%dx%d picture=%ux%u output=%ux%u last_context=%s\n", win_w, win_h,
            p->last_pic_w, p->last_pic_h, p->last_out_w, p->last_out_h, p->last_ctx);
    perf_totals *t = &p->tot;
    fprintf(f, "lifetime: frames=%llu draws=%llu events=%llu seconds=%d\n",
            (unsigned long long)t->frames, (unsigned long long)t->draws, (unsigned long long)t->events, PERF_SECS);
    fprintf(f, "lifetime_game: emu_avg=%.3f emu_max=%.3f work_avg=%.3f work_max=%.3f copy_avg=%.3f copy_max=%.3f "
               "dispwait_avg=%.3f dispwait_max=%.3f pace_avg=%.3f pace_max=%.3f late_max=%.3f "
               "interval_avg=%.3f interval_max=%.3f tail_avg=%.3f tail_max=%.3f over_work=%u\n",
            perf_avg_ms(t->emu_sum, t->frames), perf_ms(t->emu_max), perf_avg_ms(t->work_sum, t->frames), perf_ms(t->work_max),
            perf_avg_ms(t->copy_sum, t->frames), perf_ms(t->copy_max), perf_avg_ms(t->dispwait_sum, t->frames), perf_ms(t->dispwait_max),
            perf_avg_ms(t->pace_sum, t->frames), perf_ms(t->pace_max), perf_ms(t->late_max),
            perf_avg_ms(t->interval_sum, t->frames), perf_ms(t->interval_max), perf_avg_ms(t->tail_sum, t->frames), perf_ms(t->tail_max),
            t->over_work);
    fprintf(f, "lifetime_window: gap_avg=%.3f gap_max=%.3f gap_over_18_5=%u gap_over_25=%u gap_over_33_3=%u "
               "prep_avg=%.3f prep_max=%.3f swap_avg=%.3f swap_max=%.3f draw_avg=%.3f draw_max=%.3f\n",
            perf_avg_ms(t->gap_sum, t->draws), perf_ms(t->gap_max), t->gap_185, t->gap_25, t->gap_333,
            perf_avg_ms(t->prep_sum, t->draws), perf_ms(t->prep_max), perf_avg_ms(t->swap_sum, t->draws), perf_ms(t->swap_max),
            perf_avg_ms(t->draw_sum, t->draws), perf_ms(t->draw_max));
    static const char *const wlabels[PERF_WBINS] = { "0-4", "4-8", "8-12", "12-14", "14-16", "16-17", "17-20", "20-25", "25-33", "33-50", "50+" };
    static const char *const glabels[PERF_GBINS] = { "<15", "15-17", "17-18.5", "18.5-20", "20-25", "25-33.5", "33.5-50", "50+" };
    fprintf(f, "work_hist_ms:");
    for (int i = 0; i < PERF_WBINS; i++) fprintf(f, " %s=%u", wlabels[i], t->work_hist[i]);
    fprintf(f, "\ngap_hist_ms:");
    for (int i = 0; i < PERF_GBINS; i++) fprintf(f, " %s=%u", glabels[i], t->gap_hist[i]);
    fprintf(f, "\n\n[seconds]\n");
    fprintf(f, "sec,frames,draws,full_draws,nf_draws,pic,work_avg_ms,work_max_ms,emu_avg_ms,emu_max_ms,copy_avg_ms,copy_max_ms,"
               "dispwait_avg_ms,dispwait_max_ms,pace_avg_ms,pace_max_ms,late_max_ms,interval_avg_ms,interval_max_ms,"
               "tail_avg_ms,over_work,gap_avg_ms,gap_max_ms,gap_over_18_5,gap_over_25,gap_over_33_3,"
               "prep_avg_ms,prep_max_ms,swap_avg_ms,swap_max_ms,draw_avg_ms,draw_max_ms,"
               "wake_avg_ms,wake_max_ms,pre_avg_ms,pre_max_ms,lock_avg_ms,lock_max_ms,"
               "up_avg_ms,up_max_ms,comp_avg_ms,comp_max_ms,post_avg_ms,post_max_ms,"
               "c_clr_ms,c_pre_ms,c_copy_ms,c_tube_ms,c_fps_ms,c_say_ms,ctx\n");
    int idx[PERF_SECS], n = 0;
    for (int i = 0; i < PERF_SECS; i++) if (p->used[i]) idx[n++] = i;
    for (int i = 1; i < n; i++) {
        int key = idx[i], j = i - 1;
        while (j >= 0 && p->secs[idx[j]].sec > p->secs[key].sec) { idx[j + 1] = idx[j]; j--; }
        idx[j + 1] = key;
    }
    for (int k = 0; k < n; k++) {
        perf_sec *b = &p->secs[idx[k]];
        fprintf(f, "%u,%u,%u,%u,%u,%ux%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,"
                   "%.3f,%.3f,%u,%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
                   "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%s\n",
                b->sec, b->frames, b->draws, b->full, b->nf, b->pic_w, b->pic_h,
                perf_avg_ms(b->work_sum, b->frames), perf_ms(b->work_max),
                perf_avg_ms(b->emu_sum, b->frames), perf_ms(b->emu_max),
                perf_avg_ms(b->copy_sum, b->frames), perf_ms(b->copy_max),
                perf_avg_ms(b->dispwait_sum, b->frames), perf_ms(b->dispwait_max),
                perf_avg_ms(b->pace_sum, b->frames), perf_ms(b->pace_max), perf_ms(b->late_max),
                perf_avg_ms(b->interval_sum, b->frames), perf_ms(b->interval_max),
                perf_avg_ms(b->tail_sum, b->frames), b->over_work,
                perf_avg_ms(b->gap_sum, b->draws), perf_ms(b->gap_max), b->gap_185, b->gap_25, b->gap_333,
                perf_avg_ms(b->prep_sum, b->draws), perf_ms(b->prep_max),
                perf_avg_ms(b->swap_sum, b->draws), perf_ms(b->swap_max),
                perf_avg_ms(b->draw_sum, b->draws), perf_ms(b->draw_max),
                perf_avg_ms(b->wake_sum, b->draws), perf_ms(b->wake_max),
                perf_avg_ms(b->pre_sum, b->draws), perf_ms(b->pre_max),
                perf_avg_ms(b->lock_sum, b->draws), perf_ms(b->lock_max),
                perf_avg_ms(b->up_sum, b->draws), perf_ms(b->up_max),
                perf_avg_ms(b->comp_sum, b->draws), perf_ms(b->comp_max),
                perf_avg_ms(b->post_sum, b->draws), perf_ms(b->post_max),
                perf_avg_ms(b->c_clr_sum, b->draws), perf_avg_ms(b->c_pre_sum, b->draws),
                perf_avg_ms(b->c_copy_sum, b->draws), perf_avg_ms(b->c_tube_sum, b->draws),
                perf_avg_ms(b->c_fps_sum, b->draws), perf_avg_ms(b->c_say_sum, b->draws), b->ctx);
    }
    fprintf(f, "\n[events]\n");
    fprintf(f, "slow frames (G=game frame, W=window draw; last %u of %llu)\n", p->ev_count, (unsigned long long)p->tot.events);
    uint32_t start = (p->ev_head + PERF_EVENTS - p->ev_count) % PERF_EVENTS;
    for (uint32_t i = 0; i < p->ev_count; i++) {
        perf_event *e = &p->events[(start + i) % PERF_EVENTS];
        if (e->kind == 'G')
            fprintf(f, "G t_ms=%llu sec=%u frame=%u ctx=[%s] emu_ms=%.3f work_ms=%.3f copy_ms=%.3f "
                       "dispwait_ms=%.3f pace_ms=%.3f late_ms=%.3f interval_ms=%.3f tail_ms=%.3f\n",
                    (unsigned long long)e->t_ms, e->sec, e->frame, e->ctx, perf_ms(e->emu_us), perf_ms(e->work_us),
                    perf_ms(e->copy_us), perf_ms(e->dispwait_us), perf_ms(e->pace_us), perf_ms(e->late_us),
                    perf_ms(e->interval_us), perf_ms(e->tail_us));
        else
            fprintf(f, "W t_ms=%llu sec=%u ctx=[%s] gap_ms=%.3f prep_ms=%.3f swap_ms=%.3f draw_ms=%.3f pic=%ux%u\n",
                    (unsigned long long)e->t_ms, e->sec, e->ctx, perf_ms(e->gap_us), perf_ms(e->prep_us),
                    perf_ms(e->swap_us), perf_ms(e->draw_us), e->pic_w, e->pic_h);
    }
    fclose(f);
    SDL_UnlockMutex(p->lock);
    fprintf(stderr, "frame log written: frame_log.txt (%s)\n", reason);
}

/* safe while the game thread is parked (menu) or stopped (exit) */
static void perf_flush(sdl *s, const char *reason)
{
    perf_log *p = s->plog;
    if (!p) return;
    perf_finalize(s, &p->game_acc, 1);
    perf_finalize(s, &p->win_acc, 0);
    perf_write(s, reason);
    perf_window_reset(s);
}

static void perf_exit(sdl *s, int stopped)
{
    perf_log *p = s->plog;
    if (!p) return;
    if (stopped) {
        perf_finalize(s, &p->game_acc, 1);
        perf_finalize(s, &p->win_acc, 0);
    }
    perf_write(s, "exit");
    if (p->lock) SDL_DestroyMutex(p->lock);
    free(p);
    s->plog = NULL;
}

#ifdef __SWITCH__
/* vsync on, an NTSC game, not in a netplay session and not fast or slow: the game runs at the
 * screen's 60 Hz, one frame for each refresh */
static int vsync_locked(sdl *s)
{
    return SDL_AtomicGet(&s->vsync_on) && s->cfg && !s->cfg->pal && !SDL_AtomicGet(&s->session) &&
           !SDL_AtomicGet(&s->fast) && !SDL_AtomicGet(&s->slow);
}
#endif

/* ---- the game thread's side --------------------------------------------------------------- */

static void sram_save(sdl *s)
{
    mdrt_sram *r = mdrt_get_sram(s->m);
    if (!s->sram_file[0] || !r->size || !r->dirty || s->net_sram) return;   /* (netplay: the session's own, after it ends too) */
    FILE *f = fopen(s->sram_file, "wb");
    if (!f) return;
    if (fwrite(r->bytes, 1, r->size, f) == r->size) r->dirty = 0;
    fclose(f);
}

static void sram_load(sdl *s)
{
    mdrt_sram *r = mdrt_get_sram(s->m);
    if (!s->sram_file[0] || !r->size || SDL_AtomicGet(&s->session)) return;
    FILE *f = fopen(s->sram_file, "rb");
    if (!f) return;
    if (fread(r->bytes, 1, r->size, f) != r->size) fprintf(stderr, "%s: short save RAM file\n", s->sram_file);
    fclose(f);
}

static void present(void *user, const uint16_t *px, int w, int h, int pitch)
{
    sdl *s = user;
    uint64_t perf_t0 = s->plog ? SDL_GetPerformanceCounter() : 0;
    int curve = SDL_AtomicGet(&s->curve);
#ifdef __SWITCH__
    int lock = vsync_locked(s);
    int seq = lock ? SDL_AtomicAdd(&s->present_seq, 1) + 1 : 0;
#endif
    const uint32_t *lut = colour_lut[curve];
    SDL_LockMutex(s->lock);
    for (int y = 0; y < h; y++) {
        const uint16_t *src = px + y * pitch;
        uint32_t *dst = s->picture + y * w;
        for (int x = 0; x < w; x++) {
            uint16_t c = src[x];
            dst[x] = lut[((c >> 1) & 7u) | ((c >> 2) & 0x38u) | ((c >> 3) & 0x1C0u)];
        }
    }
    s->width = w;
    s->height = h;
    s->fresh = 1;
    SDL_UnlockMutex(s->lock);
    uint64_t perf_copy = s->plog ? SDL_GetPerformanceCounter() : 0;
    if (s->plog) { s->plog->handoff_ts = perf_copy; s->plog->have_handoff = 1; }
    if (s->frame_event != (Uint32)-1 && !SDL_AtomicSet(&s->frame_posted, 1)) {   /* (the window's thread draws it now, not at its next look) */
        SDL_Event e;
        SDL_zero(e);
        e.type = s->frame_event;
        if (SDL_PushEvent(&e) != 1) SDL_AtomicSet(&s->frame_posted, 0);
    }
    if (SDL_AtomicGet(&s->capturing)) {                   /* (the frame for the replay and a recording) */
        SDL_LockMutex(s->cap_lock);
        mdrt_capture_picture(s->cap, px, w, h, pitch);
        SDL_UnlockMutex(s->cap_lock);
    }
    uint64_t perf_wait_start = s->plog ? SDL_GetPerformanceCounter() : 0;
#ifdef __SWITCH__
    if (seq) {                                            /* (the swap's wait is the frame's time) */
        SDL_LockMutex(s->present_lock);
        while (SDL_AtomicGet(&s->present_done) < seq && !SDL_AtomicGet(&s->quit) && !SDL_AtomicGet(&s->stop))
            SDL_CondWaitTimeout(s->present_cond, s->present_lock, 4);
        SDL_UnlockMutex(s->present_lock);
    }
#endif
    if (s->plog) {
        perf_log *p = s->plog;
        uint64_t now = SDL_GetPerformanceCounter();
        p->cur_present_start = perf_t0;
        p->cur_present_end = now;
        p->cur_copy_us = perf_us(p, perf_t0, perf_copy);
        p->cur_dispwait_us = perf_us(p, perf_wait_start, now);
        p->cur_present_total_us = perf_us(p, perf_t0, now);
        p->cur_present_valid = 1;
    }
}

static int held(sdl *s) { return !SDL_AtomicGet(&s->session) && (SDL_AtomicGet(&s->paused) || SDL_AtomicGet(&s->in_menu)); }

#ifdef __SWITCH__
#define SW_AUDIO_RATE 48000u
#define SW_AUDIO_BUF_FRAMES 512u
#define SW_AUDIO_BUFS 4
#define SW_AUDIO_RING 16384u
#define SW_AUDIO_RING_MASK (SW_AUDIO_RING - 1u)

static void sw_audio_clear(sdl *s)
{
    if (!s->sw_audio_lock) return;
    SDL_LockMutex(s->sw_audio_lock);
    s->sw_audio_read = s->sw_audio_write = s->sw_audio_count = 0;
    s->sw_res_on = 0;
    s->sw_res_pos = 0;
    SDL_UnlockMutex(s->sw_audio_lock);
}

static void sw_audio_push(sdl *s, const int16_t *samples, int frames)
{
    if (!SDL_AtomicGet(&s->sw_audio_on) || !s->sw_audio_lock || !s->sw_audio_ring || frames <= 0) return;
    Uint32 n = (Uint32)frames;
    if (n > SW_AUDIO_RING) { samples += 2 * (n - SW_AUDIO_RING); n = SW_AUDIO_RING; }
    SDL_LockMutex(s->sw_audio_lock);
    Uint32 freef = SW_AUDIO_RING - s->sw_audio_count;
    if (n > freef) {                                      /* (drop the oldest: keep the sound near now) */
        Uint32 drop = n - freef;
        s->sw_audio_read = (s->sw_audio_read + drop) & SW_AUDIO_RING_MASK;
        s->sw_audio_count -= drop;
    }
    Uint32 w = s->sw_audio_write;
    for (Uint32 i = 0; i < n; i++) {
        s->sw_audio_ring[w * 2] = samples[2 * i];
        s->sw_audio_ring[w * 2 + 1] = samples[2 * i + 1];
        w = (w + 1) & SW_AUDIO_RING_MASK;
    }
    s->sw_audio_write = w;
    s->sw_audio_count += n;
    SDL_UnlockMutex(s->sw_audio_lock);
}

/* the Switch's audio renderer takes 48 kHz stereo S16; we keep 4 wave buffers (about 43 ms)
 * queued and feed it from the game thread's ring. The ring starts once it has a couple of
 * frames, so small timing differences do not make gaps. */
static int sw_audio_thread(void *user)
{
    sdl *s = user;
    AudioDriver driver;
    AudioDriverWaveBuf wb[SW_AUDIO_BUFS];
    void *pool = NULL;
    size_t pool_size = (size_t)SW_AUDIO_BUFS * SW_AUDIO_BUF_FRAMES * 4;
    static const AudioRendererConfig arConfig = {
        .output_rate = AudioRendererOutputRate_48kHz,
        .num_voices = 24, .num_effects = 0, .num_sinks = 1, .num_mix_objs = 1, .num_mix_buffers = 2,
    };
    static const u8 sink_channels[] = { 0, 1 };
    Result ar_res = audrenInitialize(&arConfig);
    Result drv_res = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    bool ar_ok = R_SUCCEEDED(ar_res), drv_ok = false, started = false;
    switch_pin_current(2);                               /* (audio on core 2) */
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2Bu);
    if (ar_ok) {
        drv_res = audrvCreate(&driver, &arConfig, 2);
        drv_ok = R_SUCCEEDED(drv_res);
    }
    if (drv_ok) {
        pool = memalign(0x1000, pool_size);
        if (!pool) pool = malloc(pool_size);
        if (pool) {
            memset(pool, 0, pool_size);
            armDCacheFlush(pool, pool_size);
            int mpid = audrvMemPoolAdd(&driver, pool, pool_size);
            if (mpid >= 0) {
                audrvMemPoolAttach(&driver, mpid);
                audrvDeviceSinkAdd(&driver, AUDREN_DEFAULT_DEVICE_NAME, 2, sink_channels);
                audrvUpdate(&driver);
                if (R_SUCCEEDED(audrenStartAudioRenderer())) {
                    audrvVoiceInit(&driver, 0, 2, PcmFormat_Int16, SW_AUDIO_RATE);
                    audrvVoiceSetDestinationMix(&driver, 0, AUDREN_FINAL_MIX_ID);
                    audrvVoiceSetMixFactor(&driver, 0, 1.0f, 0, 0);
                    audrvVoiceSetMixFactor(&driver, 0, 0.0f, 0, 1);
                    audrvVoiceSetMixFactor(&driver, 0, 0.0f, 1, 0);
                    audrvVoiceSetMixFactor(&driver, 0, 1.0f, 1, 1);
                    audrvVoiceStart(&driver, 0);
                    for (int i = 0; i < SW_AUDIO_BUFS; i++) {
                        memset(&wb[i], 0, sizeof wb[i]);
                        wb[i].data_raw = pool;
                        wb[i].size = pool_size;
                        wb[i].start_sample_offset = i * (s32)SW_AUDIO_BUF_FRAMES;
                        wb[i].end_sample_offset = (i + 1) * (s32)SW_AUDIO_BUF_FRAMES;
                    }
                    started = true;
                    SDL_AtomicSet(&s->sw_audio_on, 1);
                }
            }
        }
    }
    if (!started) {
        fprintf(stderr, "switch: audio init failed (audren 0x%x, driver 0x%x)%s\n", ar_res, drv_res, pool ? "" : ", no buffer");
        if (drv_ok) audrvClose(&driver);
        if (ar_ok) audrenExit();
        free(pool);
        return 0;
    }
    int armed = 0;
    while (!SDL_AtomicGet(&s->sw_audio_quit)) {
        audrvUpdate(&driver);
        int cur = -1;
        for (int i = 0; i < SW_AUDIO_BUFS; i++) {
            if (wb[i].state == AudioDriverWaveBufState_Free || wb[i].state == AudioDriverWaveBufState_Done) { cur = i; break; }
        }
        if (cur >= 0) {
            int16_t *dst = (int16_t *)((uint8_t *)pool + (size_t)cur * SW_AUDIO_BUF_FRAMES * 4);
            Uint32 got = 0;
            SDL_LockMutex(s->sw_audio_lock);
            Uint32 avail = s->sw_audio_count;
            if (!armed && avail >= s->sw_audio_prefill) armed = 1;
            if (armed) {
                got = avail < SW_AUDIO_BUF_FRAMES ? avail : SW_AUDIO_BUF_FRAMES;
                Uint32 r = s->sw_audio_read;
                for (Uint32 i = 0; i < got; i++) {
                    dst[2 * i] = s->sw_audio_ring[((r + i) & SW_AUDIO_RING_MASK) * 2];
                    dst[2 * i + 1] = s->sw_audio_ring[((r + i) & SW_AUDIO_RING_MASK) * 2 + 1];
                }
                s->sw_audio_read = (r + got) & SW_AUDIO_RING_MASK;
                s->sw_audio_count -= got;
                if (got < SW_AUDIO_BUF_FRAMES) armed = 0;
            }
            SDL_UnlockMutex(s->sw_audio_lock);
            if (got < SW_AUDIO_BUF_FRAMES)
                memset(dst + got * 2, 0, (SW_AUDIO_BUF_FRAMES - got) * 2 * sizeof *dst);
            armDCacheFlush(dst, SW_AUDIO_BUF_FRAMES * 4);
            audrvVoiceAddWaveBuf(&driver, 0, &wb[cur]);
            audrvUpdate(&driver);
        }
        if (!SDL_AtomicGet(&s->sw_audio_quit)) audrenWaitFrame();
    }
    SDL_AtomicSet(&s->sw_audio_on, 0);
    audrvVoiceStop(&driver, 0);
    audrvClose(&driver);
    audrenExit();
    free(pool);
    return 0;
}
#endif

#ifndef __SWITCH__
/* netplay's sound: the frames go by the clock, so the sound is stretched or squeezed (by half a per
 * cent at most) to keep its queue at the latency: out samples from n, linearly */
static int stretch(sdl *s, const int16_t *in, int n)
{
    Uint32 queued = SDL_GetQueuedAudioSize(s->dev) / 4, target = (Uint32)s->queue_frames * s->rate / 60;
    double err = ((double)target - (double)queued) / (target ? target : 1);   /* (above 0: too little queued) */
    if (err > 1) err = 1;
    if (err < -1) err = -1;
    int out = (int)(n * (1.0 + 0.005 * err) + 0.5);
    if (n < 2 || out < 2) return 0;
    if ((size_t)out * 2 > s->stretched_cap) {
        int16_t *b = realloc(s->stretched, (size_t)out * 2 * sizeof *b);
        if (!b) return 0;
        s->stretched = b;
        s->stretched_cap = (size_t)out * 2;
    }
    for (int i = 0; i < out; i++) {
        double pos = (double)i * (n - 1) / (out - 1), f = pos - (int)pos;
        int k = (int)pos, k2 = k + 1 < n ? k + 1 : k;
        for (int ch = 0; ch < 2; ch++) s->stretched[2 * i + ch] = (int16_t)(in[2 * k + ch] * (1 - f) + in[2 * k2 + ch] * f);
    }
    return out;
}
#endif

#ifdef __SWITCH__
/* the frame's sound for a 60 Hz screen: the console makes it for 59.92 frames a second, so at 60 Hz
 * the ring would grow by 0.13%. Squeeze each frame (about 2 cents higher) with linear
 * interpolation; the phase and the last sample carry over from frame to frame. */
static const int16_t *sw_resample(sdl *s, const int16_t *in, int frames, int *out)
{
    const uint64_t step = ((((uint64_t)MDRT_LINES_NTSC * MDRT_LINE_MCLKS) * 60u) << 32) / MDRT_MASTER_CLOCK_NTSC;
    if (frames <= 0) { *out = 0; return in; }
    if ((size_t)frames + 1 > s->sw_resampled_cap) {
        int16_t *b = realloc(s->sw_resampled, ((size_t)frames + 1) * 2 * sizeof *b);
        if (!b) { *out = frames; return in; }
        s->sw_resampled = b;
        s->sw_resampled_cap = (size_t)frames + 1;
    }
    if (!s->sw_res_on) {                                  /* (the start: at the first sample) */
        s->sw_res_on = 1;
        s->sw_res_pos = 0;
        s->sw_res_prev[0] = in[0]; s->sw_res_prev[1] = in[1];
    }
    uint64_t pos = s->sw_res_pos;
    int n = 0;
    while ((pos >> 32) < (uint64_t)frames) {
        int k = (int)(pos >> 32);
        uint32_t f = (uint32_t)pos;
        const int16_t *a = k ? in + 2 * (k - 1) : s->sw_res_prev, *b = in + 2 * k;
        for (int c = 0; c < 2; c++)
            s->sw_resampled[2 * n + c] = (int16_t)((int64_t)a[c] + ((((int64_t)b[c] - a[c]) * f) >> 32));
        n++;
        pos += step;
    }
    s->sw_res_pos = pos - ((uint64_t)frames << 32);
    s->sw_res_prev[0] = in[2 * (frames - 1)]; s->sw_res_prev[1] = in[2 * (frames - 1) + 1];
    *out = n;
    return s->sw_resampled;
}
#endif

/* the frame's sound, at the volume; none while fast, slow, paused or in the menu (the clock paces those) */
static void audio(void *user, const int16_t *samples, int frames)
{
    sdl *s = user;
    int session = SDL_AtomicGet(&s->session);
#ifdef __SWITCH__
    if (!SDL_AtomicGet(&s->sw_audio_on) || (!session && (SDL_AtomicGet(&s->fast) || SDL_AtomicGet(&s->slow) || held(s)))) {
        s->sw_res_on = 0;
        return;
    }
#else
    if (!s->dev || (!session && (SDL_AtomicGet(&s->fast) || SDL_AtomicGet(&s->slow) || held(s)))) return;
#endif
    int vol = SDL_AtomicGet(&s->mute) ? 0 : SDL_AtomicGet(&s->volume);
    if (vol < 100) {
        size_t n = (size_t)frames * 2;
        if (n > s->loud_cap) {
            int16_t *b = realloc(s->loud, n * sizeof *b);
            if (!b) return;
            s->loud = b;
            s->loud_cap = n;
        }
        for (size_t i = 0; i < n; i++) s->loud[i] = (int16_t)(samples[i] * vol / 100);
        samples = s->loud;
    }
#ifdef __SWITCH__
    (void)session;
    if (vsync_locked(s)) {                                /* (at 60 Hz: the frame's sound squeezed) */
        int out = 0;
        samples = sw_resample(s, samples, frames, &out);
        frames = out;
    } else s->sw_res_on = 0;
    sw_audio_push(s, samples, frames);
#else
    int k = session && s->queued >= (unsigned)s->queue_frames ? stretch(s, samples, frames) : 0;
    if (k) { samples = s->stretched; frames = k; }
    SDL_QueueAudio(s->dev, samples, (Uint32)frames * 4);
    if (++s->queued == (unsigned)s->queue_frames) SDL_PauseAudioDevice(s->dev, 0);   /* start once there is some */
#endif
}

static int ending(sdl *s) { return SDL_AtomicGet(&s->quit) || SDL_AtomicGet(&s->stop); }

/* the game thread's word for the player, said by the window's (show_note) */
static void net_note(sdl *s, const char *msg)
{
    SDL_LockMutex(s->lock);
    snprintf(s->net_note, sizeof s->net_note, "%s", msg);
    SDL_UnlockMutex(s->lock);
}

/* netplay's line for the title, and its end, from the game thread (twice a second) */
static void net_status(sdl *s)
{
    if (s->waits % 30 && !SDL_AtomicGet(&s->net_leave)) return;
    if (SDL_AtomicSet(&s->net_leave, 0) && mdrt_net_state(s->net) == MDRT_NET_GO) {   /* (the player left from the menu) */
        mdrt_net_quit(s->net);
        mdrt_set_pad_source(s->m, NULL, NULL);
        mdrt_set_quiet(s->m, 0);
    }
    mdrt_net_stats st;
    mdrt_net_stats_get(s->net, &st);
    int state = mdrt_net_state(s->net);
    SDL_LockMutex(s->lock);
    if (state == MDRT_NET_ENDED || state == MDRT_NET_REFUSED) snprintf(s->net_line, sizeof s->net_line, "netplay: %s", mdrt_net_why(s->net));
    else snprintf(s->net_line, sizeof s->net_line, "netplay: %d ms, delay %d, rollback %d (%d at most)%s", st.rtt_ms, st.delay,
                  st.last_replayed, st.most_replayed, st.lost ? ", connection lost" : "");
    SDL_UnlockMutex(s->lock);
    if (state == MDRT_NET_ENDED || state == MDRT_NET_REFUSED) SDL_AtomicSet(&s->net_over, 1);
    if (st.loaded_at != s->net_loaded) {                  /* (a state loaded for everyone: played again after a rollback, the same) */
        s->net_loaded = st.loaded_at;
        net_note(s, mdrt_net_is_host(s->net) ? "state loaded for everyone" : "the host loaded a state");
    }
}

#ifdef __SWITCH__
/* video.widescreen, made on the game thread between frames (the present callback has the
 * current frame; the next beam starts at the new width). The client's wide_gameplay says
 * when the picture is gameplay: menus and cutscenes stay at 320. */
static void apply_wide(sdl *s)
{
    if (!s->m) return;
    int enabled = SDL_AtomicGet(&s->wide_want) != 0;
    int want = enabled ? MDRT_VDP_MAX_EXTRA : 0;
    if (s->o->wide_gameplay && !s->o->wide_gameplay(enabled, s->user)) want = 0;
    if (mdrt_wide(s->m) != want) {
        if (mdrt_set_wide(s->m, want) < 0) {
            fprintf(stderr, "switch: widescreen %s failed\n", want ? "on" : "off");
            SDL_AtomicSet(&s->wide_want, mdrt_wide(s->m));
            if (s->o->wide_gameplay) s->o->wide_gameplay(0, s->user);
        }
    }
    int shift = want > 0 && s->o->wide_shift ? s->o->wide_shift(s->user) : 0;
    if (shift < 0 || shift > MDRT_VDP_MAX_EXTRA * 4) shift = 0;
    mdrt_set_wide_shift(s->m, shift);
    int left_clamp = want > 0 && s->o->wide_left_clamp ? s->o->wide_left_clamp(s->user) : 0;
    mdrt_set_wide_left_clamp(s->m, left_clamp);
}
#endif

static int frame_wait(void *user)
{
    sdl *s = user;
    uint64_t fw_entry = SDL_GetPerformanceCounter();
    uint32_t fw_budget_us = 0;
#ifdef __SWITCH__
    apply_wide(s);
#endif
    if (SDL_AtomicGet(&s->session)) {                     /* netplay: by the clock; time spent waiting on the other not made up */
        s->waits++;
        net_status(s);
        uint64_t freq = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
        uint64_t period = freq * mdrt_frame_mclks(s->m) / mdrt_master_clock(s->m);
        if (!s->next_tick) s->next_tick = now;
        s->next_tick += s->net_idle;                      /* (a frame given back stays given) */
        s->net_idle = 0;
        if (now > s->next_tick + period * 4) s->next_tick = now;   /* (far behind: from now) */
        s->next_tick += period;
        while ((now = SDL_GetPerformanceCounter()) < s->next_tick && !ending(s)) {
            uint64_t ms = (s->next_tick - now) * 1000 / freq;
            if (ms > 1) SDL_Delay((Uint32)(ms - 1));
        }
        return ending(s);
    }
    if (++s->waits % 300 == 0) sram_save(s);              /* every 5 s when written */
    int was_held = 0;
    if (held(s) && !ending(s)) {
        was_held = 1;
        if (s->plog) perf_game_pause(s);
        SDL_AtomicSet(&s->perf_parked, 1);
        while (held(s) && !ending(s)) {
            if (!SDL_AtomicGet(&s->in_menu) && SDL_AtomicSet(&s->step, 0)) break;   /* one frame on */
            SDL_Delay(5);
        }
        SDL_AtomicSet(&s->perf_parked, 0);
    }
#ifdef __SWITCH__
    apply_wide(s);                                        /* (a change made in the menu) */
#endif
    int fm = SDL_AtomicSet(&s->fm_want, 0);               /* the player's FM chip, between frames */
    if (fm) mdrt_set_fm(s->m, mdrt_fm_cores((fm - 1) / 2), (fm - 1) % 2);
    int fast = SDL_AtomicGet(&s->fast), slow = SDL_AtomicGet(&s->slow), speed = SDL_AtomicGet(&s->fast_speed);
#ifdef __SWITCH__
    /* the console's own frame length, not the sound queue: SDL's Switch audio queue drains
     * slower than 48 kHz and held the game near 51 FPS */
    if (vsync_locked(s)) {
        /* the screen's 60 Hz: present waits for the frame's swap. A floor of a refresh keeps the
         * pace if a swap returns early (its buffer was free) */
        s->next_tick = 0;
        uint64_t freq = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
        uint64_t period = freq / 60;
        fw_budget_us = (uint32_t)(period * 1000000ull / freq);
        if (s->frame_start) {
            while (!ending(s) && now - s->frame_start < period) {
                uint64_t ms = (period - (now - s->frame_start)) * 1000 / freq;
                if (ms > 1) SDL_Delay((Uint32)(ms - 1));
                now = SDL_GetPerformanceCounter();
            }
        }
        s->frame_start = now;
    } else if (!fast || speed) {
        s->frame_start = 0;
        uint64_t freq = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
        uint64_t period = freq * mdrt_frame_mclks(s->m) / mdrt_master_clock(s->m);
        if (slow) period *= 2;
        if (fast) period /= (uint64_t)speed;
        fw_budget_us = (uint32_t)(period * 1000000ull / freq);
        if (!s->next_tick || now > s->next_tick + period * 4) s->next_tick = now;
        s->next_tick += period;
        while ((now = SDL_GetPerformanceCounter()) < s->next_tick && !ending(s)) {
            uint64_t ms = (s->next_tick - now) * 1000 / freq;
            if (ms > 1) SDL_Delay((Uint32)(ms - 1));
        }
    } else { s->next_tick = 0; s->frame_start = 0; }
#else
    if (s->dev && !fast && !slow) {                       /* the sound */
        if (s->queued >= (unsigned)s->queue_frames) {
            Uint32 enough = (Uint32)((unsigned)s->queue_frames * s->rate / 60 * 4);
            while (SDL_GetQueuedAudioSize(s->dev) > enough && !ending(s)) SDL_Delay(1);
        }
        s->next_tick = 0;
    } else if (!fast || speed) {                          /* no sound, slow motion, fast-forward: the clock */
        uint64_t freq = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
        uint64_t period = freq * mdrt_frame_mclks(s->m) / mdrt_master_clock(s->m);
        if (slow) period *= 2;
        if (fast) period /= (uint64_t)speed;
        if (!s->next_tick || now > s->next_tick + period * 4) s->next_tick = now;
        s->next_tick += period;
        while ((now = SDL_GetPerformanceCounter()) < s->next_tick && !ending(s)) {
            uint64_t ms = (s->next_tick - now) * 1000 / freq;
            if (ms > 1) SDL_Delay((Uint32)(ms - 1));
        }
    } else s->next_tick = 0;
#endif
    if (!was_held && s->plog) perf_record_game_frame(s, fw_entry, SDL_GetPerformanceCounter(), fw_budget_us);
    return ending(s);
}

/* the host's Reset in a session, once, with its first pad's buttons (MDRT_NET_RESET_BIT): every
 * machine's console powered on again at the frame they are for */
static void take_reset(sdl *s, uint16_t buttons[MDRT_PADS])
{
    if (SDL_AtomicSet(&s->net_reset, 0)) buttons[0] |= MDRT_NET_RESET_BIT;
}

static void input(void *user, uint16_t buttons[MDRT_PADS])
{
    sdl *s = user;
    for (int p = 0; p < MDRT_PADS; p++) buttons[p] = (uint16_t)SDL_AtomicGet(&s->buttons[p]);
    take_reset(s, buttons);                               /* (a session the client made: its local input reads these) */
}

/* the file the requests name: the platform's slot (the game thread's copy, until the next handshake) */
static const char *request_path(void *user);
static uint8_t *read_file(const char *path, size_t *size, const char **why);

/* (a session's, net_states) a state every machine played into the slot's file the window asked
 * for; none yet, and nothing is written (the window says so when no file comes) */
static void net_save(sdl *s)
{
    const char *path = request_path(s);
    size_t size = 0;
    const void *st = path ? mdrt_net_confirmed_state(s->net, &size, NULL) : NULL;
    FILE *f = st ? fopen(path, "wb") : NULL;
    if (!f) return;
    fwrite(st, 1, size, f);
    fclose(f);
}

/* (a session's host, net_states) the slot's state for everyone, when it may be loaded here */
static void net_load(sdl *s)
{
    const char *path = request_path(s), *why = NULL;
    size_t size = 0;
    uint8_t *b = path ? read_file(path, &size, &why) : NULL;
    if (!mdrt_net_is_host(s->net)) why = "only the host loads states";
    else if (!b) why = "the state could not be read";
    else if (!mdrt_state_fits(s->m, b, size)) why = "that state is not this game's (another version or FM core)";
    else if (s->o->state_check && (why = s->o->state_check(b, size, s->user)) != NULL) {}
    else if (mdrt_net_load(s->net, b, size)) why = "the state could not be sent";
    free(b);
    net_note(s, why ? why : "sending the state to everyone");
}

static unsigned requests(void *user)
{
    sdl *s = user;
    unsigned r = 0;
    if (SDL_AtomicGet(&s->session)) {                     /* (netplay: the window's, as net_states has them) */
        int saves = SDL_AtomicSet(&s->saves, 0), loads = SDL_AtomicSet(&s->loads, 0);
        if (s->o->net_states && s->net && mdrt_net_state(s->net) == MDRT_NET_GO) {
            if (saves) net_save(s);
            if (loads) net_load(s);
        }
        return 0;
    }
    if (SDL_AtomicSet(&s->saves, 0)) r |= MDRT_REQUEST_SAVE;
    if (SDL_AtomicSet(&s->loads, 0)) r |= MDRT_REQUEST_LOAD;
    if (SDL_AtomicGet(&s->rewind)) r |= MDRT_REQUEST_REWIND;
    return r;
}

static const char *request_path(void *user)
{
    sdl *s = user;
    SDL_LockMutex(s->lock);
    snprintf(s->game_path, sizeof s->game_path, "%s", s->req_path);
    SDL_UnlockMutex(s->lock);
    return s->game_path[0] ? s->game_path : NULL;
}

/* the client waits on netplay: a millisecond (until a datagram comes), a leaving seen to */
static int idle(void *user)
{
    sdl *s = user;
    uint64_t t0 = SDL_GetPerformanceCounter();
    if (SDL_AtomicGet(&s->session) && SDL_AtomicGet(&s->net_leave)) net_status(s);
    if (s->net_udp) mdrt_udp_wait(s->net_udp, 1);
    else SDL_Delay(1);
    s->net_idle += SDL_GetPerformanceCounter() - t0;
    return ending(s);
}

/* the window's sessions: each player's buttons from the window's players in turn */
static void net_input(void *user, uint16_t b[MDRT_PADS])
{
    sdl *s = user;
    for (int p = 0; p < MDRT_PADS; p++) b[p] = (uint16_t)SDL_AtomicGet(&s->buttons[p]);
    take_reset(s, b);
}

static int game_thread(void *user)
{
    sdl *s = user;
#ifdef __SWITCH__
    switch_pin_current(1);                               /* (game work on core 1) */
#endif
    sram_load(s);
    s->game(s->m, s->user);
    perf_game_pause(s);
    sram_save(s);
    SDL_AtomicSet(&s->done, 1);
    return 0;
}

/* ---- the game: started, stopped -------------------------------------------------------------- */

/* a new console and the game on it, from the start */
static int start_game(sdl *s)
{
    s->m = mdrt_new(s->cfg);
    if (!s->m) return 0;
    int adaptor = s->adaptor;                             /* (in the ports at power on; in a session, pads 3 or 4 played: 4 Way Play) */
    if (SDL_AtomicGet(&s->session) && s->net) adaptor = (mdrt_net_all_pads(s->net) & 0xC) ? MDRT_ADAPTOR_EA4WAY : MDRT_ADAPTOR_NONE;
    mdrt_pads_set_adaptor(mdrt_get_pads(s->m), adaptor);
    s->net_sram = SDL_AtomicGet(&s->session);             /* (a session's console: the player's save file left as it was) */
    s->net_loaded = 0;
    if (SDL_AtomicGet(&s->session) && s->net) {           /* (netplay: from this power on) */
        mdrt_set_net(s->m, s->net);
        mdrt_net_start(s->net, s->m);
    }
    if (s->o->options_use && s->opt_values) s->o->options_use(s->opt_values, s->user);   /* (the client's, for this game) */
    const char *save = s->o->sram_file ? s->o->sram_file(s->user) : NULL;
    snprintf(s->sram_file, sizeof s->sram_file, "%s", save ? save : s->o->sram_path ? s->o->sram_path : "");
    s->waits = s->queued = 0;
    s->next_tick = 0;
#ifdef __SWITCH__
    sw_audio_clear(s);
#else
    if (s->dev) { SDL_PauseAudioDevice(s->dev, 1); SDL_ClearQueuedAudio(s->dev); }
#endif
    SDL_AtomicSet(&s->done, 0);
    SDL_AtomicSet(&s->stop, 0);
    SDL_AtomicSet(&s->fm_want, 0);
#ifdef __SWITCH__
    SDL_AtomicSet(&s->wide_want, s->widescreen ? MDRT_VDP_MAX_EXTRA : 0);   /* (apply_wide sets the width in gameplay) */
#endif
    SDL_AtomicSet(&s->perf_parked, 0);
    perf_session_reset(s);
    s->thread = SDL_CreateThread(game_thread, "game", s);
    if (!s->thread) { mdrt_free(s->m); s->m = NULL; }
    return s->thread != NULL;
}

/* the game asked to return (mdrt_wait_vblank nonzero) and its console freed; 0 when it would not
 * stop in 3 seconds (then it is left running: the process ends it) */
static int stop_game(sdl *s)
{
    if (!s->thread) return 1;
    SDL_AtomicSet(&s->stop, 1);
    for (int i = 0; i < 300 && !SDL_AtomicGet(&s->done); i++) SDL_Delay(10);
    if (!SDL_AtomicGet(&s->done)) return 0;
    SDL_WaitThread(s->thread, NULL);
    s->thread = NULL;
    mdrt_free(s->m);
    s->m = NULL;
    SDL_AtomicSet(&s->stop, 0);
    perf_session_reset(s);
    return 1;
}

/* ---- the ROM ------------------------------------------------------------------------------------ */

static uint8_t *read_file(const char *path, size_t *size, const char **why)
{
    FILE *f = fopen(path, "rb");
    if (!f) { *why = "cannot open it"; return NULL; }
    uint8_t *b = NULL;
    long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    if (n <= 0 || (unsigned long)n > ROM_MAX) *why = n <= 0 ? "it is empty, or not a file" : "it is too large for a cartridge";
    else if (fseek(f, 0, SEEK_SET) || !(b = malloc((size_t)n))) *why = "cannot read it";
    else if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; *why = "cannot read it"; }
    fclose(f);
    *size = b ? (size_t)n : 0;
    return b;
}

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

/* the client's verdict on a file (NULL: it will do); with use, it becomes the game's ROM (only
 * while the game is stopped) */
static const char *try_rom(sdl *s, const char *path, int use)
{
    size_t n;
    const char *why = NULL;
    uint8_t *b = read_file(path, &n, &why);
    if (!b) return why;
    why = s->o->rom_check(b, n, s->user);
    if (why || !use) { free(b); return why; }
    if (s->o->rom_use) s->o->rom_use(b, n, s->user);
    free(s->rom);
    s->rom = b;
    s->rom_size = n;
    snprintf(s->rom_name, sizeof s->rom_name, "%s", path);
    return NULL;
}

/* this run's ROM: the command line's, else the one chosen last, else the client's default; when
 * none will do, why the one given or chosen would not, or why the default's file would not (one
 * that is not there says nothing: the menu's hint does) */
static int first_rom(sdl *s, char *msg, size_t size)
{
    const char *tries[2] = { s->o->rom_path, NULL };
    const char *chosen = mdrt_settings_get(s->set, "game.rom");
    if (!tries[0]) { tries[0] = chosen && *chosen ? chosen : s->o->rom_default; tries[1] = chosen && *chosen ? s->o->rom_default : NULL; }
    msg[0] = 0;
    for (int i = 0; i < 2; i++) {
        if (!tries[i] || !*tries[i]) continue;
        const char *why = try_rom(s, tries[i], 1);
        if (!why) return 1;
        FILE *f = fopen(tries[i], "rb");
        if ((f || tries[i] != s->o->rom_default) && !msg[0]) snprintf(msg, size, "%s: %s", base_name(tries[i]), why);
        if (f) fclose(f);
    }
    return 0;
}

/* ---- the settings ------------------------------------------------------------------------------ */

static void settings_write(sdl *s)
{
    if (!mdrt_settings_dirty(s->set)) return;
    size_t n = mdrt_settings_format(s->set, NULL, 0);
    char *text = malloc(n);
    FILE *f = text ? fopen(s->set_path, "wb") : NULL;
    if (f) {
        mdrt_settings_format(s->set, text, n);
        if (fwrite(text, 1, n - 1, f) == n - 1) mdrt_settings_clean(s->set);
        fclose(f);
    }
    free(text);
    s->set_saved = SDL_GetTicks();
}

static SDL_Scancode bound(const char *name)
{
    SDL_Scancode k = name && *name ? SDL_GetScancodeFromName(name) : SDL_SCANCODE_UNKNOWN;
    if (name && *name && k == SDL_SCANCODE_UNKNOWN) fprintf(stderr, "settings: no key called \"%s\"\n", name);
    return k;
}

/* a control's key: a name, perhaps after Shift+, Ctrl+ or Alt+ */
static SDL_Scancode bound_mod(const char *name, Uint16 *mod)
{
    *mod = 0;
    for (int i = 0; name && i < 3; i++)
        if (!strncmp(name, key_mods[i].name, strlen(key_mods[i].name))) { *mod = key_mods[i].mod; name += strlen(key_mods[i].name); break; }
    return bound(name);
}

static int named(const char *v, const char *const *names, int n, int fallback)
{
    for (int i = 0; v && i < n; i++) if (!strcmp(v, names[i])) return i;
    return fallback;
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* s into to (size bytes), cut at its end or, tail, at its start (a path's end matters most) */
static void put_text(char *to, size_t size, const char *s, int tail)
{
    size_t n = strlen(s);
    if (tail && n >= size) { s += n - (size - 1); n = size - 1; }
    if (n >= size) n = size - 1;
    memcpy(to, s, n);
    to[n] = 0;
}

/* ---- the client's options ------------------------------------------------------------------------- */

/* the choice of an option standing for numbers that stands for v, or -1 */
static int numbered(const mdrt_sdl_option *op, int v)
{
    for (int c = 0; c < op->count; c++) if (op->numbers[c] == v) return c;
    return -1;
}

/* an option's value made one it takes: a choice's index, or a number within its range; a choice
 * standing for numbers, a choice's number or one within its range (that one its custom choice) */
static void option_value(sdl *s, int i)
{
    const mdrt_sdl_option *op = &s->o->options[i];
    int *v = &s->opt_values[i];
    if (op->count <= 0) { *v = clamp(*v, op->min, op->max); return; }
    if (!op->numbers) { *v = clamp(*v, 0, op->count - 1); return; }
    if (numbered(op, *v) >= 0) return;
    if (*v < op->min || *v > op->max) { *v = op->numbers[clamp(op->def, 0, op->count - 1)]; return; }
    struct custom *c = &s->opt_custom[i];
    c->has = 1;
    c->number = *v;
    snprintf(c->label, sizeof c->label, "custom (%d%s)", *v, op->unit ? op->unit : "");
    c->labels[op->count] = c->label;
}

/* an option changed on the page (the item's value: a choice's index, or the number; which -1:
 * none, the values read from the settings): the client hears of it, and the settings keep it and
 * any the client changed (the rest as they were written); nonzero when the client changed others */
static int option_changed(sdl *s, int which, int value)
{
    const mdrt_sdl_option *op;
    if (which >= 0) {
        op = &s->o->options[which];
        if (op->numbers) value = value < op->count ? op->numbers[clamp(value, 0, op->count - 1)] : s->opt_custom[which].number;
        s->opt_values[which] = value;
    }
    int *was = malloc((size_t)s->o->noptions * sizeof *was);
    if (was) memcpy(was, s->opt_values, (size_t)s->o->noptions * sizeof *was);
    int changed = s->o->options_changed ? s->o->options_changed(which, s->opt_values, s->user) : 0;
    for (int i = 0; i < s->o->noptions; i++) {           /* (a preset may change them all) */
        option_value(s, i);
        if (i != which && was && was[i] == s->opt_values[i]) continue;
        op = &s->o->options[i];
        int v = s->opt_values[i];
        if (op->numbers && numbered(op, v) >= 0) mdrt_settings_set(s->set, op->key, op->names[numbered(op, v)]);
        else if (op->count > 0 && !op->numbers) mdrt_settings_set(s->set, op->key, op->names[v]);
        else mdrt_settings_set_int(s->set, op->key, v);
    }
    free(was);
    return changed;
}

/* the client's options from the settings, each kept there (its default when missing) */
static void options_from_settings(sdl *s)
{
    const mdrt_sdl_options *o = s->o;
    s->opt_values = calloc((size_t)o->noptions, sizeof *s->opt_values);
    s->opt_custom = calloc((size_t)o->noptions, sizeof *s->opt_custom);
    if (!s->opt_values || !s->opt_custom) { free(s->opt_values); s->opt_values = NULL; return; }   /* (no page) */
    for (int i = 0; i < o->noptions; i++) {
        const mdrt_sdl_option *op = &o->options[i];
        if (op->count > 0) {
            int def = clamp(op->def, 0, op->count - 1);
            mdrt_settings_default(s->set, op->key, op->names[def]);
            const char *v = mdrt_settings_get(s->set, op->key);
            s->opt_values[i] = named(v, op->names, op->count, def);
            if (op->browse && s->o->options_pick && v && *v && named(v, op->names, op->count, -1) < 0) {   /* (a path found before) */
                char why[200] = "";
                int k = s->o->options_pick(i, v, why, sizeof why, s->user);
                if (k >= 0 && k < op->count) s->opt_values[i] = k;
                else fprintf(stderr, "%s: %s (%s instead)\n", v, why[0] ? why : "not one it takes", op->names[def]);
            }
            if (!op->numbers) continue;
            struct custom *c = &s->opt_custom[i];
            if (!(c->labels = calloc((size_t)op->count + 1, sizeof *c->labels))) { free(s->opt_values); s->opt_values = NULL; return; }
            for (int k = 0; k < op->count; k++) c->labels[k] = op->labels ? op->labels[k] : op->names[k];
            char *end;
            long n = v ? strtol(v, &end, 10) : 0;
            if (named(v, op->names, op->count, -1) < 0 && v && end != v && !*end && n >= op->min && n <= op->max) s->opt_values[i] = (int)n;
            else s->opt_values[i] = op->numbers[s->opt_values[i]];
        } else {
            char v[24];
            snprintf(v, sizeof v, "%d", op->def);
            mdrt_settings_default(s->set, op->key, v);
            s->opt_values[i] = mdrt_settings_get_int(s->set, op->key, op->def);
        }
        option_value(s, i);
    }
    option_changed(s, -1, 0);                             /* (the client's: a preset agreeing with them) */
}

/* the pages of the client's options: its own, or the one of them all */
static int client_pages(const sdl *s) { return s->o->npages > 0 ? s->o->npages : 1; }

/* the most pads the client's game plays online (mdrt_sdl_options.net_pads: two unless it says more) */
static int game_pads(const sdl *s) { int k = s->o->net_pads; return k <= 2 ? 2 : k > MDRT_PADS ? MDRT_PADS : k; }

static mdrt_sdl_page client_page(const sdl *s, int p)
{
    if (s->o->npages <= 0) return (mdrt_sdl_page){ s->o->options_title, s->o->options_note, 0, s->o->noptions };
    mdrt_sdl_page cp = s->o->pages[clamp(p, 0, s->o->npages - 1)];
    cp.first = clamp(cp.first, 0, s->o->noptions);
    cp.count = clamp(cp.count, 0, s->o->noptions - cp.first);
    return cp;
}

/* lines of text as text items (to stop, or its end): a tab's right at the right */
static void text_items(mdrt_menu *m, char *line, const char *stop)
{
    for (char *end; *line && (!stop || line < stop); line = end) {
        end = line + strcspn(line, "\n");
        if (stop && end > stop) end = (char *)stop;
        char *next = *end && end != stop ? end + 1 : end, *tab = memchr(line, '\t', (size_t)(end - line));
        char keep = *end;
        *end = 0;
        if (tab) *tab = 0;
        mdrt_menu_item *it = mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, line);
        if (it && tab) put_text(it->detail, sizeof it->detail, tab + 1, 0);
        if (tab) *tab = '\t';
        *end = keep;
        end = next;
    }
}

/* the client's lines under the page's options (options_text). In sections (a \f before each, its
 * first line its title): the lines before the first, then a choice of the sections (LEFT / RIGHT
 * step through them), then the lines of the one chosen */
static void client_text(sdl *s, mdrt_menu *m, const int *values)
{
    static char text[16384];
    text[0] = 0;
    if (!s->o->options_text) return;
    int page = s->o->npages > 0 ? s->cpage : 0;
    s->o->options_text(page, values, text, sizeof text, s->user);
    text[sizeof text - 1] = 0;
    char *at[SECTIONS], *p = strchr(text, '\f');
    s->nsec = 0;
    while (p && s->nsec < SECTIONS) {                     /* (each section: its title line, then its lines) */
        at[s->nsec] = p + 1;
        size_t n = strcspn(p + 1, "\n\f");
        snprintf(s->sec_title[s->nsec], sizeof s->sec_title[0], "%.*s", (int)(n < sizeof s->sec_title[0] ? n : sizeof s->sec_title[0] - 1), p + 1);
        s->sec_name[s->nsec] = s->sec_title[s->nsec];
        s->nsec++;
        p = strchr(p + 1, '\f');
    }
    char *first = strchr(text, '\f');
    text_items(m, text, first);
    if (!s->nsec) return;
    int k = s->sec[page % SECTIONS] = clamp(s->sec[page % SECTIONS], 0, s->nsec - 1);
    char label[48];
    snprintf(label, sizeof label, "%d of %d", k + 1, s->nsec);
    mdrt_menu_add_choice(m, I_CSECTION, label, s->sec_name, s->nsec, k);
    char *lines = at[k] + strcspn(at[k], "\n\f"), *stop = strchr(at[k], '\f');
    if (*lines == '\n') text_items(m, lines + 1, stop);
}

/* an option on the page */
static void option_item(sdl *s, mdrt_menu *m, int i)
{
    const mdrt_sdl_option *op = &s->o->options[i];
    const struct custom *c = &s->opt_custom[i];
    int v = s->opt_values[i];
    if (op->count <= 0) mdrt_menu_add_number(m, I_COPTION + i, op->label, v, op->min, op->max, op->step > 0 ? op->step : 1, op->unit);
    else if (!op->numbers) mdrt_menu_add_choice(m, I_COPTION + i, op->label, op->labels ? op->labels : op->names, op->count, v);
    else mdrt_menu_add_choice(m, I_COPTION + i, op->label, c->labels, op->count + c->has, numbered(op, v) >= 0 ? numbered(op, v) : op->count);
    mdrt_menu_item *it;
    if (op->browse && op->count > 0 && (it = mdrt_menu_add(m, I_CBROWSE + i, MDRT_ITEM_ACTION, op->browse->label ? op->browse->label : "Find"))) {
        if (s->o->options_detail) s->o->options_detail(i, v, it->detail, sizeof it->detail, s->user);
        else put_text(it->detail, sizeof it->detail, op->names[clamp(v, 0, op->count - 1)], 1);
    }
}

/* in a session, the values its game plays by (options_session), or NULL: none (yet) */
static const int *session_values(sdl *s)
{
    if (!SDL_AtomicGet(&s->session) || !s->o->options_session || !s->opt_values) return NULL;
    if (!s->sess_values && !(s->sess_values = calloc((size_t)s->o->noptions, sizeof *s->sess_values))) return NULL;
    memcpy(s->sess_values, s->opt_values, (size_t)s->o->noptions * sizeof *s->sess_values);
    return s->o->options_session(s->sess_values, s->user) ? s->sess_values : NULL;
}

/* an option as the session plays it (v): greyed, its choice's label or its number */
static void option_shown(sdl *s, mdrt_menu *m, int i, int v)
{
    const mdrt_sdl_option *op = &s->o->options[i];
    const char *const *labels = op->labels ? op->labels : op->names;
    mdrt_menu_item *it = mdrt_menu_add(m, I_COPTION + i, MDRT_ITEM_TEXT, op->label);
    if (!it) return;
    int k = op->count > 0 ? (op->numbers ? numbered(op, v) : clamp(v, 0, op->count - 1)) : -1;
    if (k >= 0) put_text(it->detail, sizeof it->detail, labels[k], 1);
    else if (op->count > 0 && op->numbers) snprintf(it->detail, sizeof it->detail, "custom (%d%s)", v, op->unit ? op->unit : "");
    else snprintf(it->detail, sizeof it->detail, "%d%s", v, op->unit ? op->unit : "");
}

/* the FM core and chip a console is made with: the client's, else the settings' */
static void fm_from_settings(sdl *s)
{
    if (s->cfg->fm_core) return;
    const char *want = mdrt_settings_get(s->set, "audio.fm_core");
    for (int i = 0; mdrt_fm_cores(i); i++) if (want && !strcmp(want, mdrt_fm_cores(i))) s->cfg->fm_core = mdrt_fm_cores(i);
    s->cfg->fm_model = named(mdrt_settings_get(s->set, "audio.fm_chip"), chip_name, 2, MDRT_FM_YM2612);
}

/* the file read (or begun), every setting given its default, the keys looked up */
static void settings_load(sdl *s)
{
    const mdrt_sdl_options *o = s->o;
    s->set = mdrt_settings_new();
    s->set_path = o->settings_path ? o->settings_path : "settings.ini";   /* (in the directory the game runs in) */
    FILE *f = fopen(s->set_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *text = n > 0 ? malloc((size_t)n) : NULL;
        if (text && fread(text, 1, (size_t)n, f) == (size_t)n) mdrt_settings_parse(s->set, text, (size_t)n);
        free(text);
        fclose(f);
    } else {
        static const char head[] =
            "# pulseman's settings for this game, kept by the game (and its menu, on Esc): edit them while\n"
            "# it is closed. Keys are SDL's key names, empty for none: A, 1, F1, Up, Return, Space, Tab,\n"
            "# Backspace, Escape, Left Shift, Right Ctrl, Keypad 8, PageUp, or the key's own sign (, . - =).\n"
            "# On a Mac the function keys need Fn held, unless they are set to act as F1, F2 ...\n"
            "# video.upscaler: off, scale2x, scale3x, mmpx2x, mmpx4x, xbr2x, xbr3x or xbr4x (pixel-art\n"
            "# magnification, before the scaling). video.scale: sharp, integer or fit. video.aspect: square or 4:3. video.colours:\n"
            "# standard, full or console (the levels a console puts out). video.blend: off, dither or soft.\n"
            "# video.scanlines: off, light, medium or heavy. video.mask: off, aperture, slot or dot.\n"
            "# video.vsync: on (frames shown in step with the screen: no tearing) or off.\n"
#ifdef __SWITCH__
            "# video.widescreen: off or 16:9 (the H40 picture wider, square aspect).\n"
#endif
            "# audio.volume: 0-100.\n"
            "# audio.device: empty for the default. audio.latency: frames of sound queued (1-10).\n"
            "# audio.fm_core: nuked or ymfm. audio.fm_chip: YM2612 or YM3438.\n"
            "# general.fast_forward: times the speed while it is held (0: as fast as it goes).\n"
            "# general.frame_log: 1 collects frame timing and writes frame_log.txt when the menu opens\n"
            "# and on exit; 0 off.\n"
            "# capture.replay: the seconds kept for the replay (0: off). capture.gif_scale: 1-3. A\n"
            "# control's key may have Shift+, Ctrl+ or Alt+ before it.\n"
            "# netplay (the Online page): role host, join or both (each connecting to the other at once);\n"
            "# address: the other's (join, both); port: the host's, or both's; delay: input delay, frames;\n"
            "# name: the player's, which the other is shown.\n";
        mdrt_settings_parse(s->set, head, sizeof head - 1);
    }
    const char *defaults[][2] = {
        { "game.rom", "" },
        { "window.width", "960" }, { "window.height", "672" }, { "window.fullscreen", "0" },
        { "video.upscaler", "off" }, { "video.scale", "sharp" }, { "video.aspect", "square" }, { "video.colours", "standard" },
        { "video.blend", "off" }, { "video.scanlines", "off" }, { "video.mask", "off" }, { "video.vsync", "on" },
#ifdef __SWITCH__
        { "video.widescreen", "off" },
#endif
        { "audio.volume", "100" }, { "audio.mute", "0" }, { "audio.device", "" },
#ifdef __SWITCH__
        { "audio.latency", "4" },                           /* (a little more margin on Switch) */
#else
        { "audio.latency", "3" },
#endif
        { "audio.fm_core", mdrt_fm_core() }, { "audio.fm_chip", "YM2612" },
        { "general.fast_forward", "4" }, { "general.screenshots", "screenshots" },
    };
    for (size_t i = 0; i < sizeof defaults / sizeof *defaults; i++) mdrt_settings_default(s->set, defaults[i][0], defaults[i][1]);
    if (s->o->net_identity) {                             /* (the Online page's: a client that plays online) */
        mdrt_settings_default(s->set, "netplay.role", "host");
        mdrt_settings_default(s->set, "netplay.address", "");
        mdrt_settings_default(s->set, "netplay.port", "7000");
        mdrt_settings_default(s->set, "netplay.delay", "2");
        mdrt_settings_default(s->set, "netplay.name", "");
        mdrt_settings_default(s->set, "netplay.here", "1");
        mdrt_settings_default(s->set, "netplay.players", "2");
        snprintf(s->net_name, sizeof s->net_name, "%s", mdrt_settings_get(s->set, "netplay.name") ? mdrt_settings_get(s->set, "netplay.name") : "");
        s->net_role = named(mdrt_settings_get(s->set, "netplay.role"), net_role_name, 3, NET_HOST);
        snprintf(s->net_addr, sizeof s->net_addr, "%s", mdrt_settings_get(s->set, "netplay.address") ? mdrt_settings_get(s->set, "netplay.address") : "");
        s->net_port = clamp(mdrt_settings_get_int(s->set, "netplay.port", MDRT_UDP_PORT), 1, 65535);
        s->net_delay = clamp(mdrt_settings_get_int(s->set, "netplay.delay", 2), 0, MDRT_NET_MAX_DELAY);
        s->net_here = clamp(mdrt_settings_get_int(s->set, "netplay.here", 1), 1, MDRT_PADS - 1);
        s->net_all = clamp(mdrt_settings_get_int(s->set, "netplay.players", 2), 2, MDRT_PADS);
    }
    for (int p = 0; p < MDRT_PADS; p++) {
        char k[48];
        for (int b = 0; b < BUTTONS; b++) {
            snprintf(k, sizeof k, "pad%d.%s", p + 1, button_name[b]);
            mdrt_settings_default(s->set, k, button_default[p][b]);
            s->button_key[p][b] = bound(mdrt_settings_get(s->set, k));
        }
        for (int t = 0; t < TURBOS; t++) {
            snprintf(k, sizeof k, "pad%d.%s", p + 1, turbo_name[t]);
            mdrt_settings_default(s->set, k, "");
            s->turbo_key[p][t] = bound(mdrt_settings_get(s->set, k));
        }
        snprintf(k, sizeof k, "player%d.controller", p + 1);
        static const char *const slot[MDRT_PADS] = { "1", "2", "3", "4" };
        mdrt_settings_default(s->set, k, slot[p]);
        s->player_ctrl[p] = clamp(mdrt_settings_get_int(s->set, k, p + 1), 0, SLOTS);
    }
    for (int i = 0; i < CBUTTONS; i++) {
        char k[48];
        snprintf(k, sizeof k, "controller.%s", cbutton_name[i]);
        mdrt_settings_default(s->set, k, cbutton_default[i]);
        const char *v = mdrt_settings_get(s->set, k);
#ifdef __SWITCH__
        if (i >= 4 && i < 8) {                            /* (no 6-button pad on the Switch: X, Y, Z, Mode are off) */
            if (v && *v) mdrt_settings_set(s->set, k, "");
            s->cbutton[i] = CTRL_NONE;
            continue;
        }
#endif
        s->cbutton[i] = cin_from_name(v);
        if (v && *v && s->cbutton[i] == CTRL_NONE) fprintf(stderr, "settings: no controller button called \"%s\"\n", v);
    }
    for (int i = 0; i < K_COUNT; i++) {
        mdrt_settings_default(s->set, cctrl_setting[i], cctrl_default[i]);
        const char *v = mdrt_settings_get(s->set, cctrl_setting[i]);
        s->ctrl_key[i] = cin_from_name(v);
        if (v && *v && s->ctrl_key[i] == CTRL_NONE) fprintf(stderr, "settings: no controller button called \"%s\"\n", v);
    }
    mdrt_settings_default(s->set, "input.adaptor", "none");
    mdrt_settings_default(s->set, "controller.dead_zone", "50");
    mdrt_settings_default(s->set, "general.turbo_rate", "10");
    s->adaptor = named(mdrt_settings_get(s->set, "input.adaptor"), adaptor_name, 2, MDRT_ADAPTOR_NONE);
    s->dead_zone = clamp(mdrt_settings_get_int(s->set, "controller.dead_zone", 50), 5, 95);
    s->turbo_rate = clamp(mdrt_settings_get_int(s->set, "general.turbo_rate", 10), 1, 30);
    for (int i = 0; i < K_COUNT; i++) {
        mdrt_settings_default(s->set, key_setting[i][0], key_setting[i][1]);
        s->key[i] = bound_mod(mdrt_settings_get(s->set, key_setting[i][0]), &s->key_mod[i]);
    }
    s->scale = named(mdrt_settings_get(s->set, "video.scale"), scale_name, 3, MDRT_SCALE_SHARP);
    const char *up = mdrt_settings_get(s->set, "video.upscaler");
    for (int i = 0; i < MDRT_UPSCALE_COUNT; i++) {
        s->upscale_label[i] = mdrt_upscale_label(i);
        if (up && !strcmp(up, mdrt_upscale_name(i))) s->upscale = i;
    }
    s->colours = named(mdrt_settings_get(s->set, "video.colours"), colours_name, 3, 0);
    SDL_AtomicSet(&s->curve, colours_curve[s->colours]);
    s->blend = named(mdrt_settings_get(s->set, "video.blend"), blend_name, MDRT_BLEND_COUNT, MDRT_BLEND_OFF);
    s->scanlines = named(mdrt_settings_get(s->set, "video.scanlines"), scanlines_name, MDRT_SCANLINES_COUNT, MDRT_SCANLINES_OFF);
    s->mask = named(mdrt_settings_get(s->set, "video.mask"), mask_name, MDRT_MASK_COUNT, MDRT_MASK_OFF);
    s->vsync = named(mdrt_settings_get(s->set, "video.vsync"), off_on, 2, 1);
    s->aspect = o->aspect ? MDRT_ASPECT_4_3 : named(mdrt_settings_get(s->set, "video.aspect"), aspect_name, 2, MDRT_ASPECT_SQUARE);
#ifdef __SWITCH__
    s->widescreen = named(mdrt_settings_get(s->set, "video.widescreen"), widescreen_name, 2, 0);
    SDL_AtomicSet(&s->wide_want, s->widescreen ? MDRT_VDP_MAX_EXTRA : 0);
#endif
    SDL_AtomicSet(&s->volume, clamp(mdrt_settings_get_int(s->set, "audio.volume", 100), 0, 100));
    SDL_AtomicSet(&s->mute, mdrt_settings_get_int(s->set, "audio.mute", 0) != 0);
    s->queue_frames = clamp(mdrt_settings_get_int(s->set, "audio.latency", 3), 1, 10);
    SDL_AtomicSet(&s->fast_speed, clamp(mdrt_settings_get_int(s->set, "general.fast_forward", 4), 0, 100));
    mdrt_settings_default(s->set, "general.states", "states");
    mdrt_settings_default(s->set, "general.slot", "1");
    mdrt_settings_default(s->set, "general.show_fps", "0");
    s->show_fps = mdrt_settings_get_int(s->set, "general.show_fps", 0) != 0;
    mdrt_settings_default(s->set, "general.frame_log", "0");
    s->frame_log = mdrt_settings_get_int(s->set, "general.frame_log", 0) != 0;
    s->slot = clamp(mdrt_settings_get_int(s->set, "general.slot", 1), 1, SLOT_COUNT);
    s->pending = -1;
    if (o->noptions > 0) options_from_settings(s);
#ifdef __SWITCH__
    mdrt_settings_default(s->set, "capture.replay", "0");   /* (the 20 s replay costs CPU every frame) */
#else
    mdrt_settings_default(s->set, "capture.replay", "20");
#endif
    mdrt_settings_default(s->set, "capture.gif_scale", "1");
    mdrt_settings_default(s->set, "general.videos", "videos");
    int secs = mdrt_settings_get_int(s->set, "capture.replay", 0);
    for (int i = 0; i < 5; i++) if (replay_secs[i] <= secs) s->replay = i;   /* (the nearest below) */
    static const char *const gone[] = { "key.save_state", "key.load_state", "key.fullscreen", "capture.format", "capture.ffmpeg",
                                        "capture.video_scale", "switch.replay_perf" };
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++) mdrt_settings_remove(s->set, gone[i]);   /* (an older build's) */
    s->gif_scale = clamp(mdrt_settings_get_int(s->set, "capture.gif_scale", 1), 1, 3) - 1;
    settings_write(s);                                    /* (a new file, or new settings: written now) */
}

/* ---- the window's title, screenshots, full screen ------------------------------------------- */

static int saving_percent(sdl *s);
static void say(sdl *s, uint32_t ms, const char *fmt, const char *arg);

/* the title: the game's, paused, recording (for how long), saving a capture (how far) */
static void title_now(sdl *s)
{
    if (SDL_GetTicks() < s->notice_until) return;
    s->notice_until = 0;
    size_t n = (size_t)snprintf(s->title, sizeof s->title, "%s", s->o->title ? s->o->title : "pulseman");
    if (SDL_AtomicGet(&s->paused) && !s->menu_open && n < sizeof s->title) n += (size_t)snprintf(s->title + n, sizeof s->title - n, " - paused");
    if (s->rec && n < sizeof s->title) {
        uint32_t t = (SDL_GetTicks() - s->rec_since) / 1000;
        n += (size_t)snprintf(s->title + n, sizeof s->title - n, " - recording %u:%02u", t / 60, t % 60);
    }
    int pc = saving_percent(s);
    if (pc >= 0 && n < sizeof s->title) n += (size_t)snprintf(s->title + n, sizeof s->title - n, " - saving the GIF, %d%%", pc);
    if (SDL_AtomicGet(&s->session) && n < sizeof s->title) {
        SDL_LockMutex(s->lock);
        if (s->net_line[0]) snprintf(s->title + n, sizeof s->title - n, " - %.120s", s->net_line);
        SDL_UnlockMutex(s->lock);
    }
    SDL_SetWindowTitle(s->win, s->title);
}

/* a change, for a moment in the title (and on the console) */
static void notice(sdl *s, const char *msg)
{
    snprintf(s->title, sizeof s->title, "%s - %s", s->o->title ? s->o->title : "pulseman", msg);
    SDL_SetWindowTitle(s->win, s->title);
    s->notice_until = SDL_GetTicks() + 2000;
    printf("%s\n", msg);
    fflush(stdout);
#ifdef __SWITCH__
    say(s, 4000, "%.60s", msg);                       /* (no window title on Switch: say it on the picture) */
#endif
}

static void volume_notice(sdl *s)
{
    char msg[48];
    snprintf(msg, sizeof msg, "volume %d%%%s", SDL_AtomicGet(&s->volume), SDL_AtomicGet(&s->mute) ? " (muted)" : "");
    notice(s, msg);
}

/* a new file in a directory (made if need be), named for the game and the time: the first name not
 * taken; NULL when none can be made */
static FILE *new_file(sdl *s, const char *dir, const char *prefix, const char *ext, char *path, size_t size)
{
    const char *name = s->o->app ? s->o->app : "pulseman";
    make_dir(dir);
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
    for (int k = 1; k < 100; k++) {
        if (k == 1) snprintf(path, size, "%s/%s%s-%s%s", dir, prefix, name, stamp, ext);
        else snprintf(path, size, "%s/%s%s-%s-%d%s", dir, prefix, name, stamp, k, ext);
        FILE *t = fopen(path, "rb");
        if (t) { fclose(t); continue; }
        return fopen(path, "wb");
    }
    return NULL;
}

/* the picture as it stands, to a PNG in the screenshots' directory */
static void screenshot(sdl *s)
{
    SDL_LockMutex(s->lock);
    int w = s->width, h = s->height;
    size_t n = w ? mdrt_png_encode(s->picture, w, h, w, NULL, 0) : 0;
    uint8_t *png = n ? malloc(n) : NULL;
    if (png) mdrt_png_encode(s->picture, w, h, w, png, n);
    SDL_UnlockMutex(s->lock);
    if (!png) return;
    const char *dir = mdrt_settings_get(s->set, "general.screenshots");
    if (!dir || !*dir) dir = ".";
    char path[1024];
    FILE *f = new_file(s, dir, "", ".png", path, sizeof path);
    char msg[1100];
    if (f && fwrite(png, 1, n, f) == n) snprintf(msg, sizeof msg, "screenshot: %s", path);
    else snprintf(msg, sizeof msg, "screenshot: cannot write in %s", dir);
    if (f) fclose(f);
    free(png);
    notice(s, msg);
}

/* the renderer's presents in step with the screen's refresh, or each as soon as it is drawn (a
 * renderer that cannot, the software one: as it is). Before SDL 2.0.18 only as the renderer was made. */
static void set_vsync(sdl *s)
{
#ifdef __SWITCH__
    SDL_AtomicSet(&s->vsync_on, s->vsync ? 1 : 0);
    if (s->ren) swgl_set_vsync(s->ren, s->vsync);
#else
#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (s->ren) SDL_RenderSetVSync(s->ren, s->vsync);
#else
    (void)s;
#endif
#endif
}

#ifndef __SWITCH__
static int is_fullscreen(sdl *s) { return (SDL_GetWindowFlags(s->win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0; }

static void set_fullscreen(sdl *s, int on)
{
    SDL_SetWindowFullscreen(s->win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    mdrt_settings_set_int(s->set, "window.fullscreen", on);
    s->redraw = 1;
}
#endif


/* ---- captures: the replay, recordings, and saving them ------------------------------------- */

static double frame_rate(sdl *s)
{
    return s->cfg->pal ? (double)MDRT_MASTER_CLOCK_PAL / (MDRT_LINE_MCLKS * MDRT_LINES_PAL)
                       : (double)MDRT_MASTER_CLOCK_NTSC / (MDRT_LINE_MCLKS * MDRT_LINES_NTSC);
}

/* the frames kept for the replay, and whether the game thread hands them over */
static void capture_set(sdl *s)
{
    SDL_LockMutex(s->cap_lock);
    mdrt_capture_keep(s->cap, (int)(replay_secs[s->replay] * frame_rate(s) + 0.5));
    SDL_UnlockMutex(s->cap_lock);
    SDL_AtomicSet(&s->capturing, s->replay > 0 || s->rec != NULL);
}

/* a clip being saved as a GIF, on a thread of its own (one saves at a time, under save_lock) */
typedef struct clip_save {
    mdrt_clip *clip;
    FILE *src;                  /* a recording's file (closed and removed after), or NULL */
    char src_path[1100], path[1100], msg[1200];
    int curve, gif_scale;
    double fps;
    volatile long frames, done; /* (how far, for the title) */
    SDL_mutex *lock;
    SDL_Thread *thread;
    SDL_atomic_t finished;
} clip_save;

static void put_file(void *user, const void *b, size_t n) { (void)fwrite(b, 1, n, user); }   /* (ferror at the end) */

static int save_thread(void *user)
{
    clip_save *v = user;
#ifdef __SWITCH__
    switch_pin_current(2);                               /* (GIF encoding on core 2, below audio) */
#endif
    SDL_LockMutex(v->lock);
    long frames = mdrt_clip_frames(v->clip, NULL, NULL);
    v->frames = frames > 0 ? frames : 1;
    FILE *f = fopen(v->path, "wb");
    int ok = 0;
    if (f) {
        ok = mdrt_clip_gif(v->clip, v->curve, v->gif_scale, v->fps, put_file, f, &v->done);
        ok = !ferror(f) && ok;
        fclose(f);
    }
    if (!ok) remove(v->path);
    if (ok) snprintf(v->msg, sizeof v->msg, "saved: %s", v->path);
    else snprintf(v->msg, sizeof v->msg, "could not save the GIF");
    mdrt_clip_free(v->clip);
    if (v->src) { fclose(v->src); remove(v->src_path); }
    SDL_UnlockMutex(v->lock);
    SDL_AtomicSet(&v->finished, 1);
    return 0;
}

/* a clip saved (from the replay, or a recording's file at src_path); 0 when it cannot be started */
static int start_saving(sdl *s, mdrt_clip *clip, FILE *src, const char *src_path)
{
    int slot = 0;
    while (slot < 4 && s->clips[slot]) slot++;
    clip_save *v = slot < 4 ? calloc(1, sizeof *v) : NULL;
    const char *dir = mdrt_settings_get(s->set, "general.videos");
    if (!dir || !*dir) dir = ".";
    FILE *f = v ? new_file(s, dir, "", ".gif", v->path, sizeof v->path) : NULL;
    if (!f) {
        notice(s, slot < 4 ? "cannot write a GIF there" : "still saving the last ones");
        free(v);
        mdrt_clip_free(clip);
        if (src) { fclose(src); remove(src_path); }
        return 0;
    }
    fclose(f);                                            /* (the name taken; written by the thread) */
    v->clip = clip;
    v->src = src;
    if (src_path) snprintf(v->src_path, sizeof v->src_path, "%s", src_path);
    v->curve = SDL_AtomicGet(&s->curve);
    v->gif_scale = s->gif_scale + 1;
    v->fps = frame_rate(s);
    v->lock = s->save_lock;
    v->thread = SDL_CreateThread(save_thread, "capture", v);
    if (!v->thread) { remove(v->path); free(v); mdrt_clip_free(clip); if (src) { fclose(src); remove(src_path); } return 0; }
    s->clips[slot] = v;
    return 1;
}

/* how far the clip saving now is (-1: none saving) */
static int saving_percent(sdl *s)
{
    int pc = -1;
    for (int i = 0; i < 4; i++) {
        clip_save *v = s->clips[i];
        if (v && !SDL_AtomicGet(&v->finished)) {
            long n = v->frames, d = v->done;
            int p = n > 0 ? (int)(d * 100 / n) : 0;
            if (p > pc) pc = p;
        }
    }
    return pc;
}

/* the saves finished: their answers in the title; with wait, until none is left */
static void check_saves(sdl *s, int wait)
{
    for (int i = 0; i < 4; i++) {
        clip_save *v = s->clips[i];
        if (!v || (!SDL_AtomicGet(&v->finished) && !wait)) continue;
        SDL_WaitThread(v->thread, NULL);
        notice(s, v->msg);
        free(v);
        s->clips[i] = NULL;
    }
}

/* the replay: the last seconds kept, saved (the replay keeps on from now); what became of it */
static const char *save_replay(sdl *s)
{
    const char *msg = "saving the replay";
    SDL_LockMutex(s->cap_lock);
    mdrt_clip *clip = s->replay ? mdrt_capture_take(s->cap) : NULL;
    SDL_UnlockMutex(s->cap_lock);
    if (!s->replay) msg = "the replay is off (in the menu: Capture)";
    else if (!clip) msg = "no replay yet";
    else if (!start_saving(s, clip, NULL, NULL)) return "";   /* (it says why) */
    notice(s, msg);
    return msg;
}

/* a recording started (to a file in the videos' directory), or stopped and saved */
static void record(sdl *s)
{
    if (!s->rec) {
        const char *dir = mdrt_settings_get(s->set, "general.videos");
        FILE *f = new_file(s, dir && *dir ? dir : ".", ".recording-", ".clip", s->rec_path, sizeof s->rec_path);
        if (f) fclose(f);
        f = f ? fopen(s->rec_path, "w+b") : NULL;          /* (written, then read back) */
        if (!f) { notice(s, "cannot record there"); return; }
        s->rec = f;
        s->rec_since = SDL_GetTicks();
        SDL_LockMutex(s->cap_lock);
        mdrt_capture_record(s->cap, f);
        SDL_UnlockMutex(s->cap_lock);
        capture_set(s);
        notice(s, "recording");
        return;
    }
    SDL_LockMutex(s->cap_lock);
    mdrt_capture_record(s->cap, NULL);
    long n = mdrt_capture_recorded(s->cap);
    SDL_UnlockMutex(s->cap_lock);
    FILE *f = s->rec;
    s->rec = NULL;
    capture_set(s);
    mdrt_clip *clip = n > 0 && fflush(f) == 0 ? mdrt_clip_file(f) : NULL;
    if (!clip) {
        fclose(f);
        remove(s->rec_path);
        notice(s, n < 0 ? "the recording could not be written (the disk full?)" : "nothing was recorded");
        return;
    }
    if (start_saving(s, clip, f, s->rec_path)) notice(s, "saving the recording");
}

/* a second on: the title's clock, and a recording that could not be written stopped */
static void capture_status(sdl *s)
{
    if (!s->rec && saving_percent(s) < 0) return;
    if (SDL_GetTicks() - s->status_at < 500) return;
    s->status_at = SDL_GetTicks();
    if (s->rec) {
        SDL_LockMutex(s->cap_lock);
        long n = mdrt_capture_recorded(s->cap);
        SDL_UnlockMutex(s->cap_lock);
        if (n < 0) record(s);
    }
    title_now(s);
}

/* ---- the menu ------------------------------------------------------------------------------------ */

#ifndef __SWITCH__
static const char *key_name(SDL_Scancode k) { return k == SDL_SCANCODE_UNKNOWN ? "none" : SDL_GetScancodeName(k); }
#endif

/* a control's key as the settings and the menu name it: "F12", "Shift+F12" ("" for none) */
static const char *control_name(sdl *s, int c, char *buf, size_t n)
{
    const char *m = "";
    for (int i = 0; i < 3; i++) if (s->key_mod[c] == key_mods[i].mod) m = key_mods[i].name;
    snprintf(buf, n, "%s%s", s->key[c] == SDL_SCANCODE_UNKNOWN ? "" : m, s->key[c] == SDL_SCANCODE_UNKNOWN ? "" : SDL_GetScancodeName(s->key[c]));
    return buf;
}

#ifndef __SWITCH__
static void control_detail(sdl *s, int c, char *buf, size_t n)
{
    control_name(s, c, buf, n);
    if (!buf[0]) snprintf(buf, n, "none");
}
#endif

static int is_rom_name(const char *name)
{
    static const char *const ext[] = { ".gen", ".md", ".bin", ".smd" };
    size_t n = strlen(name);
    for (size_t i = 0; i < sizeof ext / sizeof *ext; i++) {
        size_t e = strlen(ext[i]);
        if (n > e && !SDL_strcasecmp(name + n - e, ext[i])) return 1;
    }
    return 0;
}

static int sep(char c) { return c == '/' || c == '\\'; }

/* the length of a root: "/", "C:\" or "sdmc:/"; 0 when there is none */
static size_t path_root(const char *dir)
{
    if (sep(dir[0])) return 1;
    if (dir[0] && dir[1] == ':' && sep(dir[2])) return 3;
    const char *colon = strchr(dir, ':');
    if (colon && colon > dir && sep(colon[1])) return (size_t)(colon - dir) + 2;
    return 0;
}

/* the directory above (none at a root: "/", "C:\" or "sdmc:/") */
static int dir_up(char *dir)
{
    size_t n = strlen(dir), root = path_root(dir);
    if (n <= root) return 0;
    while (n > root + 1 && sep(dir[n - 1])) dir[--n] = 0;
    while (n > root && !sep(dir[n - 1])) n--;
    if (n > root) n--;                                    /* (the separator, unless it is the root's) */
    dir[n > root ? n : root] = 0;
    if (!dir[0]) { dir[0] = '.'; dir[1] = 0; }
    return 1;
}

static void join(char *out, size_t size, const char *dir, const char *name)
{
    size_t n = strlen(dir);
    snprintf(out, size, "%s%s%s", dir, n && sep(dir[n - 1]) ? "" : (char[2]){ SEP, 0 }, name);
}

static int by_name(const void *a, const void *b)
{
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    int dx = sep(x[strlen(x) - 1]), dy = sep(y[strlen(y) - 1]);
    return dx != dy ? dy - dx : SDL_strcasecmp(x, y);
}

static void free_entries(sdl *s)
{
    for (int i = 0; i < s->nentries; i++) free(s->entries[i]);
    free(s->entries);
    s->entries = NULL;
    s->nentries = 0;
}

/* a file a listing shows: a ROM (files NULL), else one whose name ends in one of files' endings
 * (spaces between) */
static int listed_file(const char *name, const char *files)
{
    if (!files) return is_rom_name(name);
    size_t n = strlen(name);
    for (const char *e = files; *e;) {
        while (*e == ' ') e++;
        size_t k = strcspn(e, " ");
        if (k && n > k && !SDL_strncasecmp(name + n - k, e, k)) return 1;
        e += k;
    }
    return 0;
}

/* the directory's folders and the files it lists (listed_file), folders first (hidden ones left out) */
static void list_dir(sdl *s, const char *dir, const char *files)
{
    free_entries(s);
    DIR *d = opendir(dir);
    struct dirent *e;
    int cap = 0;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[2048];
        struct stat st;
        join(path, sizeof path, dir, e->d_name);
        if (stat(path, &st)) continue;
        int folder = S_ISDIR(st.st_mode);
        if (!folder && !listed_file(e->d_name, files)) continue;
        if (s->nentries == cap) {
            char **more = realloc(s->entries, (size_t)(cap = cap ? 2 * cap : 64) * sizeof *more);
            if (!more) break;
            s->entries = more;
        }
        size_t n = strlen(e->d_name) + 2;
        char *name = malloc(n);
        if (!name) break;
        snprintf(name, n, "%s%s", e->d_name, folder ? (char[2]){ SEP, 0 } : "");
        s->entries[s->nentries++] = name;
    }
    if (d) closedir(d);
    if (s->nentries) qsort(s->entries, (size_t)s->nentries, sizeof *s->entries, by_name);
}

/* a path the settings keep: inside the working directory, from there (the folder can move) */
static void kept_path(char *out, size_t size, const char *path)
{
    char cwd[1024];
    size_t n = get_cwd(cwd, sizeof cwd) ? strlen(cwd) : 0;
    if (n && !strncmp(path, cwd, n) && sep(path[n])) snprintf(out, size, "%s", path + n + 1);
    else snprintf(out, size, "%s", path);
}

static void build_page(sdl *s, int page, int select);
static void net_begin(sdl *s);

/* the Players page's choices: none, then each controller slot with what is plugged into it */
static void ctrl_choices(sdl *s)
{
    snprintf(s->ctrl_label[0], sizeof s->ctrl_label[0], "none");
    for (int i = 0; i < SLOTS; i++) {
        const char *name = s->ctrl[i] ? SDL_GameControllerName(s->ctrl[i]) : NULL;
        snprintf(s->ctrl_label[i + 1], sizeof s->ctrl_label[i + 1], "controller %d: %.28s", i + 1, s->ctrl[i] ? name ? name : "?" : "none yet");
    }
    for (int i = 0; i <= SLOTS; i++) s->ctrl_choice[i] = s->ctrl_label[i];
}

/* the controller's buttons held, as the pad's (turbo_on: the turbo buttons' moment to press) */
static uint16_t ctrl_buttons(sdl *s, SDL_GameController *c, int turbo_on)
{
    static const SDL_GameControllerButton dpad[4] = { SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
                                                      SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT };
    uint16_t b = 0;
    for (int i = 0; i < 4; i++) if (SDL_GameControllerGetButton(c, dpad[i])) b |= button_bit[i];
    for (int i = 0; i < CBUTTONS; i++)
        if (s->cbutton[i] != CTRL_NONE && cin_held(c, s->cbutton[i]) && (i < 8 || turbo_on))
            b |= cbutton_bit[i];
    int x = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX), y = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
    int dead = 32767 * s->dead_zone / 100;
    if (y < -dead) b |= MDRT_PAD_UP;
    if (y > dead) b |= MDRT_PAD_DOWN;
    if (x < -dead) b |= MDRT_PAD_LEFT;
    if (x > dead) b |= MDRT_PAD_RIGHT;
    return b;
}

static SDL_GameController *player_ctrl(sdl *s, int p) { return s->player_ctrl[p] ? s->ctrl[s->player_ctrl[p] - 1] : NULL; }

/* whether a controller event (its instance id) came from player 1's controller */
static int ctrl_is_p1(sdl *s, SDL_JoystickID id)
{
    SDL_GameController *c = player_ctrl(s, 0);
    return c && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c)) == id;
}

/* a controller plugged in (device index): into the first free slot, unless it is open already */
static void ctrl_added(sdl *s, int index)
{
    if (!SDL_IsGameController(index)) return;
    SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(index);
    for (int i = 0; i < SLOTS; i++)
        if (s->ctrl[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(s->ctrl[i])) == id) return;
    for (int i = 0; i < SLOTS; i++)
        if (!s->ctrl[i]) { s->ctrl[i] = SDL_GameControllerOpen(index); break; }
}

/* a controller pulled out (instance id): its slot empty, the others where they were */
static void ctrl_removed(sdl *s, SDL_JoystickID id)
{
    for (int i = 0; i < SLOTS; i++)
        if (s->ctrl[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(s->ctrl[i])) == id) {
            SDL_GameControllerClose(s->ctrl[i]);
            s->ctrl[i] = NULL;
        }
}

/* ---- save slots ------------------------------------------------------------------------------ */

/* a slot's file (0: the Autosave's), with ext after its name (".state", ".png", ".state.new") */
static void slot_path(sdl *s, char *out, size_t n, int slot, const char *ext)
{
    const char *dir = mdrt_settings_get(s->set, "general.states");
    if (!dir || !*dir) dir = ".";
    if (slot) snprintf(out, n, "%s/slot%d%s", dir, slot, ext);
    else snprintf(out, n, "%s/autosave%s", dir, ext);
}

static long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) ? -1 : (long)st.st_size;
}

/* "Slot 3  16 Oct 14:03", or "Slot 3  empty"; 1 when it holds a state */
static int slot_label(sdl *s, int slot, char *out, size_t n)
{
    char path[1100];
    struct stat st;
    slot_path(s, path, sizeof path, slot, ".state");
    char name[24];
    if (slot) snprintf(name, sizeof name, "Slot %d", slot);
    else snprintf(name, sizeof name, "Autosave");
    if (stat(path, &st)) { snprintf(out, n, "%s  empty", name); return 0; }
    char when[32];
    time_t t = st.st_mtime;
    strftime(when, sizeof when, "%d %b %H:%M", localtime(&t));
    snprintf(out, n, "%s  %s", name, when);
    return 1;
}

/* the selected slot's picture beside the list (none when it has none) */
static void slot_picture(sdl *s)
{
    mdrt_menu_item *it = s->menu.count ? &s->menu.items[s->menu.sel] : NULL;
    s->menu.image = NULL;
    if (!it || it->id < I_SLOT || it->id > I_SLOT + SLOT_COUNT) return;
    char path[1100];
    size_t n = 0;
    const char *why = NULL;
    slot_path(s, path, sizeof path, it->id - I_SLOT, ".png");
    if (file_size(path) <= 0) return;
    uint8_t *png = read_file(path, &n, &why);
    int w, h;
    if (png && !mdrt_png_decode(png, n, s->thumb, PIC_W, PIC_H, &w, &h)) {
        s->menu.image = s->thumb;
        s->menu.image_w = w;
        s->menu.image_h = h;
        s->menu.image_pitch = PIC_W;
    }
    free(png);
}

static const char *core_label(const char *core) { return !strcmp(core, "nuked") ? "Nuked-OPN2" : core; }

static void build_page(sdl *s, int page, int select)
{
    mdrt_menu *m = &s->menu;
    mdrt_menu_item *it;
    int running = s->thread != NULL;
    s->page = page;
    s->confirm = 0;
    s->binding = -1;
    s->capture = CTRL_NONE;
    switch (page) {
    case PAGE_MAIN:
        mdrt_menu_page(m, s->o->title ? s->o->title : "pulseman");
        if (running) mdrt_menu_add(m, I_RESUME, MDRT_ITEM_ACTION, "Resume");
        if (s->o->rom_check && (it = mdrt_menu_add(m, I_ROM, MDRT_ITEM_ACTION, "Game ROM")))
            put_text(it->detail, sizeof it->detail, s->rom ? base_name(s->rom_name) : "none", 1);
        if (running) {
            mdrt_menu_add(m, I_RESET, MDRT_ITEM_ACTION, "Reset");
            mdrt_menu_add(m, I_SAVE, MDRT_ITEM_ACTION, "Save state");
            mdrt_menu_add(m, I_LOAD, MDRT_ITEM_ACTION, "Load state");
        }
        mdrt_menu_add(m, I_VIDEO, MDRT_ITEM_ACTION, "Video");
        mdrt_menu_add(m, I_CAPTURE, MDRT_ITEM_ACTION, "Capture");
        mdrt_menu_add(m, I_SOUND, MDRT_ITEM_ACTION, "Sound");
        mdrt_menu_add(m, I_PLAYERS, MDRT_ITEM_ACTION, "Players");
        if (s->o->net_identity && (it = mdrt_menu_add(m, I_NET, MDRT_ITEM_ACTION, "Online play")))
            snprintf(it->detail, sizeof it->detail, "%s", SDL_AtomicGet(&s->session) ? "playing" : "");
        for (int p = 0; s->opt_values && p < client_pages(s); p++) {
            mdrt_sdl_page cp = client_page(s, p);
            if (cp.title) mdrt_menu_add(m, I_CPAGE + p, MDRT_ITEM_ACTION, cp.title);
        }
        mdrt_menu_add(m, I_OPTIONS, MDRT_ITEM_ACTION, "Options");
#ifdef __SWITCH__
        mdrt_menu_add(m, I_KEYS, MDRT_ITEM_ACTION, "Controls");
#else
        mdrt_menu_add(m, I_KEYS, MDRT_ITEM_ACTION, "Keys");
#endif
        mdrt_menu_add(m, I_QUIT, MDRT_ITEM_ACTION, "Quit");
        if (!running && s->o->rom_check) snprintf(m->subtitle, sizeof m->subtitle, "Choose a ROM to play");
        break;
    case PAGE_VIDEO:
        mdrt_menu_page(m, "Video");
        mdrt_menu_add_choice(m, I_UPSCALE, "Upscaler", s->upscale_label, MDRT_UPSCALE_COUNT, s->upscale);
        mdrt_menu_add_choice(m, I_SCALE, "Scaling", scale_name, 3, s->scale);
        mdrt_menu_add_choice(m, I_ASPECT, "Aspect", aspect_label, 2, s->aspect);
#ifdef __SWITCH__
        mdrt_menu_add_choice(m, I_WIDESCREEN, "Widescreen", widescreen_label, 2, s->widescreen);
#endif
        mdrt_menu_add_choice(m, I_COLOURS, "Colours", colours_label, 3, s->colours);
        mdrt_menu_add_choice(m, I_BLEND, "Blend", blend_label, MDRT_BLEND_COUNT, s->blend);
        mdrt_menu_add_choice(m, I_SCANLINES, "Scanlines", scanlines_name, MDRT_SCANLINES_COUNT, s->scanlines);
        mdrt_menu_add_choice(m, I_MASK, "Mask", mask_label, MDRT_MASK_COUNT, s->mask);
#ifndef __SWITCH__
        mdrt_menu_add_choice(m, I_FULL, "Full screen", off_on, 2, is_fullscreen(s));
#endif
        mdrt_menu_add_choice(m, I_VSYNC, "Vsync", off_on, 2, s->vsync);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        snprintf(m->subtitle, sizeof m->subtitle, "Sharp: smooth edges. Integer: even pixels. Fit: fills.");
        break;
    case PAGE_CLIENT: {                                   /* a page of the client's own options */
        mdrt_sdl_page cp = client_page(s, s->cpage);
        mdrt_menu_page(m, cp.title ? cp.title : "");
        if (cp.note) put_text(m->subtitle, sizeof m->subtitle, cp.note, 0);
        const int *sv = session_values(s);                /* (online: the session's, greyed) */
        if (sv) put_text(m->subtitle, sizeof m->subtitle, "Online: the host's, for both (yours after the session)", 0);
        for (int i = cp.first; i < cp.first + cp.count; i++) {
            if (sv) option_shown(s, m, i, sv[i]);
            else option_item(s, m, i);
        }
        client_text(s, m, sv ? sv : s->opt_values);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
    }
    case PAGE_CAPTURE: {
#ifndef __SWITCH__
        char a[64], b[64];
#endif
        mdrt_menu_page(m, "Capture");
        it = mdrt_menu_add(m, I_CAP_REPLAY, s->replay ? MDRT_ITEM_ACTION : MDRT_ITEM_TEXT, "Save replay");
        if (it) {
            if (s->replay) snprintf(it->detail, sizeof it->detail, "the last %d s", replay_secs[s->replay]);
            else snprintf(it->detail, sizeof it->detail, "(off)");
        }
        if ((it = mdrt_menu_add(m, I_CAP_RECORD, MDRT_ITEM_ACTION, s->rec ? "Stop recording" : "Start recording")) && s->rec) {
            uint32_t t = (SDL_GetTicks() - s->rec_since) / 1000;
            snprintf(it->detail, sizeof it->detail, "%u:%02u", t / 60, t % 60);
        }
        mdrt_menu_add_choice(m, I_CAP_SECONDS, "Replay length", replay_label, 5, s->replay);
        mdrt_menu_add_choice(m, I_CAP_GIFSCALE, "GIF size", gif_scale_label, 3, s->gif_scale);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
#ifdef __SWITCH__
        {
            int rb = s->ctrl_key[K_REPLAY] != CTRL_NONE, cb = s->ctrl_key[K_RECORD] != CTRL_NONE;
            if (rb && cb) snprintf(m->subtitle, sizeof m->subtitle, "%s: the replay. %s: record.", cin_label(s->ctrl_key[K_REPLAY]), cin_label(s->ctrl_key[K_RECORD]));
            else if (rb) snprintf(m->subtitle, sizeof m->subtitle, "%s: the replay.", cin_label(s->ctrl_key[K_REPLAY]));
            else if (cb) snprintf(m->subtitle, sizeof m->subtitle, "%s: record.", cin_label(s->ctrl_key[K_RECORD]));
        }
#else
        control_detail(s, K_REPLAY, a, sizeof a);
        control_detail(s, K_RECORD, b, sizeof b);
        snprintf(m->subtitle, sizeof m->subtitle, "%s: the replay. %s: record.", a, b);
#endif
        break;
    }
    case PAGE_SOUND: {
        mdrt_menu_page(m, "Sound");
        mdrt_menu_add_number(m, I_VOLUME, "Volume", SDL_AtomicGet(&s->volume), 0, 100, VOLUME_STEP, "%");
        mdrt_menu_add_choice(m, I_MUTE, "Mute", off_on, 2, SDL_AtomicGet(&s->mute));
        int core = 0;
        for (int i = 0; i < s->ncores; i++) if (s->cfg->fm_core && !strcmp(s->cfg->fm_core, mdrt_fm_cores(i))) core = i;
        mdrt_menu_add_choice(m, I_FM_CORE, "FM core", s->core_label, s->ncores, core);
        mdrt_menu_add_choice(m, I_FM_CHIP, "FM chip", chip_name, 2, s->cfg->fm_model);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        snprintf(m->subtitle, sizeof m->subtitle, "YM2612: early consoles. YM3438: later ones.");
        break;
    }
    case PAGE_OPTIONS: {
        mdrt_menu_page(m, "Options");
        int speed = 2, want = SDL_AtomicGet(&s->fast_speed);
        for (int i = 0; i < 6; i++) if (fast_speeds[i] == want) speed = i;
        mdrt_menu_add_choice(m, I_FAST, "Fast-forward speed", fast_label, 6, speed);
        mdrt_menu_add_choice(m, I_FPS, "FPS counter", off_on, 2, s->show_fps);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
    }
    case PAGE_KEYS:
#ifdef __SWITCH__
        mdrt_menu_page(m, "Controls");
        snprintf(m->subtitle, sizeof m->subtitle, "A: change a button");
        mdrt_menu_add(m, I_CBUTTONS, MDRT_ITEM_ACTION, "Game buttons");
        mdrt_menu_add(m, I_CSYSTEM, MDRT_ITEM_ACTION, "System buttons");
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
#else
        mdrt_menu_page(m, "Keys");
        snprintf(m->subtitle, sizeof m->subtitle, "Enter: change one");
        for (int p = 0; p < MDRT_PADS; p++) {
            char label[48];
            for (int b = 0; b < BUTTONS; b++) {
                snprintf(label, sizeof label, "Pad %d %s", p + 1, button_label[b]);
                if ((it = mdrt_menu_add(m, I_PAD + p * BUTTONS + b, MDRT_ITEM_ACTION, label)))
                    snprintf(it->detail, sizeof it->detail, "%s", key_name(s->button_key[p][b]));
            }
            for (int t = 0; t < TURBOS; t++) {
                snprintf(label, sizeof label, "Pad %d %s", p + 1, turbo_label[t]);
                if ((it = mdrt_menu_add(m, I_TURBOKEY + p * TURBOS + t, MDRT_ITEM_ACTION, label)))
                    snprintf(it->detail, sizeof it->detail, "%s", key_name(s->turbo_key[p][t]));
            }
        }
        for (int k = 0; k < K_COUNT; k++)
            if ((it = mdrt_menu_add(m, I_CONTROL + k, MDRT_ITEM_ACTION, key_setting[k][2]))) control_detail(s, k, it->detail, sizeof it->detail);
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
#endif
    case PAGE_PLAYERS: {
        mdrt_menu_page(m, "Players");
        snprintf(m->subtitle, sizeof m->subtitle, "%s", s->adaptor ? "EA 4 Way Play: four players"
                                                                   : "Players 3 and 4: EA 4 Way Play");
        mdrt_menu_add_choice(m, I_ADAPTOR, "Controllers", adaptor_label, 2, s->adaptor);
        ctrl_choices(s);
        for (int p = 0; p < MDRT_PADS; p++) {
            char label[48];
            snprintf(label, sizeof label, "Player %d", p + 1);
            mdrt_menu_add_choice(m, I_PLAYER + p, label, s->ctrl_choice, SLOTS + 1, s->player_ctrl[p]);
        }
#ifndef __SWITCH__
        mdrt_menu_add(m, I_CBUTTONS, MDRT_ITEM_ACTION, "Controller buttons");
#endif
        int rate = 2;
        for (int i = 0; i < 6; i++) if (turbo_rates[i] == s->turbo_rate) rate = i;
        mdrt_menu_add_choice(m, I_TURBO, "Turbo", turbo_rate_label, 6, rate);
        mdrt_menu_add_number(m, I_DEADZONE, "Dead zone", s->dead_zone, 10, 90, 10, "%");
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
    }
    case PAGE_CBUTTONS:
        mdrt_menu_page(m, "Controller buttons");
#ifdef __SWITCH__
        snprintf(m->subtitle, sizeof m->subtitle, "A: change one");
#else
        snprintf(m->subtitle, sizeof m->subtitle, "Enter: change one (Esc: keep, Delete: none)");
#endif
        for (int i = 0; i < CBUTTONS; i++) {
#ifdef __SWITCH__
            if (i >= 4 && i < 8) continue;                /* (no 6-button pad on the Switch) */
#endif
            if ((it = mdrt_menu_add(m, I_CBUTTON + i, MDRT_ITEM_ACTION, cbutton_label[i])))
                snprintf(it->detail, sizeof it->detail, "%s", cin_label(s->cbutton[i]));
        }
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
    case PAGE_CSYS: {                                     /* (Switch: menu, fast-forward and rewind on controller buttons) */
        static const int sys[] = { K_MENU, K_FAST, K_REWIND };
        mdrt_menu_page(m, "System buttons");
        snprintf(m->subtitle, sizeof m->subtitle, "A: change one");
        for (size_t i = 0; i < sizeof sys / sizeof *sys; i++) {
            int k = sys[i];
            if ((it = mdrt_menu_add(m, I_CCTRL + k, MDRT_ITEM_ACTION, key_setting[k][2])))
                snprintf(it->detail, sizeof it->detail, "%s", cin_label(s->ctrl_key[k]));
        }
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        break;
    }
    case PAGE_SAVE: case PAGE_LOAD:
        mdrt_menu_page(m, page == PAGE_SAVE ? "Save state" : "Load state");
        snprintf(m->subtitle, sizeof m->subtitle, "%s", page == PAGE_SAVE ? "Only during play" : "The game goes on from it");
        for (int i = page == PAGE_LOAD ? 0 : 1; i <= SLOT_COUNT; i++) {   /* (the Autosave to load, never to save into) */
            char label[64];
            int full = slot_label(s, i, label, sizeof label);
            mdrt_menu_add(m, I_SLOT + i, page == PAGE_LOAD && !full ? MDRT_ITEM_TEXT : MDRT_ITEM_ACTION, label);
        }
        mdrt_menu_add(m, I_BACK, MDRT_ITEM_ACTION, "Back");
        mdrt_menu_select(m, select);
        slot_picture(s);
        break;
    case PAGE_ROM:
        mdrt_menu_page(m, "Choose ROM");
        list_dir(s, s->dir, NULL);
        put_text(m->subtitle, sizeof m->subtitle, s->dir, 1);
        {
            char up[1024];
            snprintf(up, sizeof up, "%s", s->dir);
            if (dir_up(up)) mdrt_menu_add(m, I_UP, MDRT_ITEM_ACTION, ".. (up)");
        }
        for (int i = 0; i < s->nentries; i++) {
            mdrt_menu_add(m, I_ENTRY + i, MDRT_ITEM_ACTION, s->entries[i]);
            if (select == I_ENTRY && s->rom && !strcmp(s->entries[i], base_name(s->rom_name))) select = I_ENTRY + i;
        }
        for (int i = 0; i < s->nentries && select == I_ENTRY; i++)     /* (else the first ROM here) */
            if (!sep(s->entries[i][strlen(s->entries[i]) - 1])) select = I_ENTRY + i;
        if (!s->nentries) mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "(no ROMs here)");
        break;
    case PAGE_PICK: {                                     /* the browser for a client's option */
        const mdrt_sdl_option *op = &s->o->options[s->pick];
        char up[1024];
        mdrt_menu_page(m, op->browse->title ? op->browse->title : op->label);
        list_dir(s, s->pick_dir, op->browse->files && *op->browse->files ? op->browse->files : " ");
        put_text(m->subtitle, sizeof m->subtitle, s->pick_dir, 1);
        if (op->browse->folders) mdrt_menu_add(m, I_USE, MDRT_ITEM_ACTION, "Use this folder");
        snprintf(up, sizeof up, "%s", s->pick_dir);
        if (dir_up(up)) mdrt_menu_add(m, I_UP, MDRT_ITEM_ACTION, ".. (up)");
        for (int i = 0; i < s->nentries; i++) mdrt_menu_add(m, I_ENTRY + i, MDRT_ITEM_ACTION, s->entries[i]);
        if (!s->nentries) mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "(empty)");
        break;
    }
    case PAGE_NET: {                                      /* two players, each at their own machine */
        int on = SDL_AtomicGet(&s->session);
        mdrt_menu_page(m, "Online play");
        SDL_LockMutex(s->lock);
        if (on) snprintf(m->subtitle, sizeof m->subtitle, "Playing online: %.120s", s->net_line[0] ? s->net_line + 9 : "connected");
        else if (s->net_line[0]) snprintf(m->subtitle, sizeof m->subtitle, "Last time: %.120s", s->net_line + 9);
        else snprintf(m->subtitle, sizeof m->subtitle, "%s", game_pads(s) > 2 ? "2 to 4 machines" : "2 machines");
        SDL_UnlockMutex(s->lock);
        char port[8];
        snprintf(port, sizeof port, "%d", s->net_port);
        if (on) mdrt_menu_add(m, I_NET_LEAVE, MDRT_ITEM_ACTION, "Leave session");
        else {
            mdrt_menu_add_field(m, I_NET_NAME, "Name", s->net_name, MDRT_NET_NAME,
                                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -_.'!?");
            mdrt_menu_add_choice(m, I_NET_ROLE, "Role", net_role_label, 3, s->net_role);
            if (s->net_role != NET_HOST)
                mdrt_menu_add_field(m, I_NET_ADDR, s->net_role == NET_JOIN ? "Host address" : "Their address", s->net_addr, 60,
                                    "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.:-[]");
            mdrt_menu_add_field(m, I_NET_PORT, s->net_role == NET_JOIN ? "Host port" : "Port", port, 5, "0123456789");
            mdrt_menu_add_number(m, I_NET_DELAY, "Input delay", s->net_delay, 0, MDRT_NET_MAX_DELAY, 1, " frames");
            int most = game_pads(s);
            if (most > 2) {                               /* (a game for more than two: players here, and the host's in all) */
                mdrt_menu_add_number(m, I_NET_HERE, "Players here", clamp(s->net_here, 1, most - 1), 1, most - 1, 1, NULL);
                if (s->net_role != NET_JOIN)
                    mdrt_menu_add_number(m, I_NET_ALL, "Total players", clamp(s->net_all, s->net_here + 1, most), 2, most, 1, NULL);
            }
            mdrt_menu_add(m, I_NET_START, MDRT_ITEM_ACTION, s->net_role == NET_HOST ? "Host game" : "Connect");
        }
        char lan[64];
        if ((it = mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "LAN address")))
            snprintf(it->detail, sizeof it->detail, "%s, port %d", mdrt_udp_lan_address(lan, sizeof lan)[0] ? lan : "none found", s->net_port);
        mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "");
        static const char *const help[3][3] = {
            { "Share your public address. Forward this", "UDP port, or play on a LAN or a VPN", "(such as Tailscale)." },
            { "The host's public, LAN or VPN address", "(add :port for another port).", "Pads: the host's first, then by join order." },
            { "Two machines: each enters the other's", "address. Most routers need no setup.", "The two games decide who is player 1." },
        };
        for (int i = 0; i < 3; i++) mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, help[s->net_role][i]);
        mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "Everyone needs this build.");
        mdrt_menu_add(m, 0, MDRT_ITEM_TEXT, "Online: no pause, rewind or save slots.");
        break;
    }
    }
    mdrt_menu_select(m, select);
    s->redraw = 1;
}

#ifdef __SWITCH__
static void warm_ready(sdl *s);
#endif

static void open_menu(sdl *s, int page, int select)
{
    s->menu_open = 1;
    SDL_AtomicSet(&s->in_menu, 1);
    if (s->plog) { s->perf_pending = 1; perf_window_reset(s); }
    memset(s->down, 0, sizeof s->down);                   /* (the game's keys let go) */
    build_page(s, page, select);
    SDL_LockMutex(s->lock);
    s->fresh = 1;
    SDL_UnlockMutex(s->lock);
    title_now(s);
}

static void close_menu(sdl *s)
{
#ifdef __SWITCH__
    if (s->warm) { s->warm = 0; warm_ready(s); }
#endif
    s->menu_open = 0;
    perf_window_reset(s);
    s->binding = -1;
    s->capture = CTRL_NONE;
    memset(s->down, 0, sizeof s->down);                   /* (the key that closed it does not reach the game) */
    for (int p = 0; p < MDRT_PADS; p++) {
        SDL_GameController *c = player_ctrl(s, p);
        s->pad_ignore[p] = c ? ctrl_buttons(s, c, 1) : 0;
    }
    SDL_AtomicSet(&s->in_menu, 0);
    SDL_LockMutex(s->lock);
    s->fresh = 1;                                         /* (the picture without the menu) */
    SDL_UnlockMutex(s->lock);
    title_now(s);
}

static void quit(sdl *s) { SDL_AtomicSet(&s->quit, 1); }

static void set_request_path(sdl *s, const char *path)
{
    SDL_LockMutex(s->lock);
    snprintf(s->req_path, sizeof s->req_path, "%s", path);
    SDL_UnlockMutex(s->lock);
}

/* a state into a slot (0: the Autosave): the game writes slotN.state.new when it can (in play),
 * which becomes slotN.state once whole, with the picture as it was asked for beside it */
static void ask_save(sdl *s, int slot)
{
    if (!s->thread || s->pending >= 0) return;
    char path[1100];
    const char *dir = mdrt_settings_get(s->set, "general.states");
    make_dir(dir && *dir ? dir : ".");
    slot_path(s, path, sizeof path, slot, ".state.new");
    remove(path);
    SDL_LockMutex(s->lock);
    if (!s->pending_pic) s->pending_pic = malloc(PIC_W * PIC_H * sizeof *s->pending_pic);
    size_t bytes = (size_t)s->width * (size_t)s->height * sizeof *s->picture;
    if (s->pending_pic && bytes && bytes <= sizeof s->picture) memcpy(s->pending_pic, s->picture, bytes);
    s->pending_w = s->width;
    s->pending_h = s->height;
    SDL_UnlockMutex(s->lock);
    set_request_path(s, path);
    s->pending = slot;
    s->pending_size = -1;
    s->pending_until = SDL_GetTicks() + 1500;
    SDL_AtomicAdd(&s->saves, 1);
}

static void ask_load(sdl *s, int slot)
{
    char path[1100], msg[64];
    slot_path(s, path, sizeof path, slot, ".state");
    char name[24];
    if (slot) snprintf(name, sizeof name, "slot %d", slot);
    else snprintf(name, sizeof name, "the Autosave");
    if (!s->thread || file_size(path) <= 0) {
        snprintf(msg, sizeof msg, "%s is empty", name);
        notice(s, msg);
        return;
    }
    set_request_path(s, path);
    SDL_AtomicAdd(&s->loads, 1);
    if (SDL_AtomicGet(&s->session)) return;               /* (netplay: the game thread says how it went) */
    snprintf(msg, sizeof msg, "state loaded: %s", name);
    notice(s, msg);
}

/* a save asked for: whole (its size has stopped changing) or not coming (out of play) */
static void check_pending(sdl *s)
{
    if (s->pending < 0) return;
    char made[1100], path[1100], msg[64];
    slot_path(s, made, sizeof made, s->pending, ".state.new");
    slot_path(s, path, sizeof path, s->pending, ".state");
    long n = file_size(made);
    if (n > 0 && n == s->pending_size) {                  /* (whole: the same size twice) */
        remove(path);                                     /* (Windows renames over nothing) */
        if (rename(made, path) == 0 && s->pending) {
            slot_path(s, path, sizeof path, s->pending, ".png");
            size_t len = s->pending_pic && s->pending_w ? mdrt_png_encode(s->pending_pic, s->pending_w, s->pending_h, s->pending_w, NULL, 0) : 0;
            uint8_t *png = len ? malloc(len) : NULL;
            FILE *f = png ? fopen(path, "wb") : NULL;
            if (f) { mdrt_png_encode(s->pending_pic, s->pending_w, s->pending_h, s->pending_w, png, len); fwrite(png, 1, len, f); fclose(f); }
            free(png);
            snprintf(msg, sizeof msg, "state saved: slot %d", s->pending);
            notice(s, msg);
        }
        s->pending = -1;
    } else if (SDL_GetTicks() > s->pending_until) {       /* not in play: nothing changed */
        remove(made);
        if (s->pending) notice(s, SDL_AtomicGet(&s->session) ? "no state to save yet" : "states are saved during play");   /* (the Autosave: the last one stays) */
        s->pending = -1;
    } else s->pending_size = n;
}

/* the game thread's word on a session's state, said */
static void show_note(sdl *s)
{
    char note[96];
    SDL_LockMutex(s->lock);
    snprintf(note, sizeof note, "%s", s->net_note);
    s->net_note[0] = 0;
    SDL_UnlockMutex(s->lock);
    if (!note[0]) return;
    notice(s, note);
    say(s, 4000, "%.60s", note);
}

/* the window closing: the game's state into the Autosave first (in play; in a session, as
 * net_states has it), then quit */
static void request_quit(sdl *s)
{
    if (!s->thread || s->quitting || (SDL_AtomicGet(&s->session) && !s->o->net_states)) { quit(s); return; }
    s->quitting = 1;
    if (s->menu_open) close_menu(s);
    SDL_AtomicSet(&s->paused, 0);
    if (s->pending >= 0) s->pending = -1;                 /* (a slot's save gives way) */
    ask_save(s, 0);
}

/* the game again from the start (the ROM page's choice first, when there is one) */
static void restart(sdl *s, const char *rom_path)
{
    if (!stop_game(s)) { snprintf(s->menu.message, sizeof s->menu.message, "The game would not stop"); return; }
    if (rom_path) {
        const char *why = try_rom(s, rom_path, 1);
        if (why) {                                        /* (it changed since it was checked) */
            snprintf(s->menu.message, sizeof s->menu.message, "%s: %s", base_name(rom_path), why);
            if (!s->rom) return;
        } else {
            char kept[1024];
            kept_path(kept, sizeof kept, rom_path);
            mdrt_settings_set(s->set, "game.rom", kept);
            snprintf(s->rom_name, sizeof s->rom_name, "%s", kept);
        }
    }
    if (!start_game(s)) { build_page(s, PAGE_MAIN, I_ROM); snprintf(s->menu.message, sizeof s->menu.message, "The game could not start"); return; }
    close_menu(s);
}

/* the input for a game button, or for a system control (I_CCTRL); -1 when refused (the menu has no button) */
static int ctrl_set(sdl *s, int id, int in)
{
    char setting[32];
    if (id >= I_CBUTTON && id < I_CBUTTON + CBUTTONS) {
        int i = id - I_CBUTTON;
        s->cbutton[i] = in;
        snprintf(setting, sizeof setting, "controller.%s", cbutton_name[i]);
    } else if (id >= I_CCTRL && id < I_CCTRL + K_COUNT) {
        int k = id - I_CCTRL;
        if (k == K_MENU && in == CTRL_NONE) return -1;
        s->ctrl_key[k] = in;
        snprintf(setting, sizeof setting, "%s", cctrl_setting[k]);
    } else return 0;
    mdrt_settings_set(s->set, setting, cin_name(in));
    return 0;
}

/* an input for the item being bound (CTRL_NONE: none); the button's other use, if it has one, is said */
static void bind_cbutton(sdl *s, int id, int in)
{
    s->binding = -1;
    s->capture = CTRL_NONE;
    if (ctrl_set(s, id, in) < 0) {
        build_page(s, s->page, id);
        snprintf(s->menu.message, sizeof s->menu.message, "The menu needs a button");
        return;
    }
    build_page(s, s->page, id);
    const char *other = NULL;
    if (in != CTRL_NONE) {
        for (int i = 0; i < CBUTTONS && !other; i++)          /* (a game button's other use) */
            if (id != I_CBUTTON + i && s->cbutton[i] == in) other = cbutton_label[i];
        for (int k = 0; k < K_COUNT && !other; k++)           /* (a system control's other use) */
            if (id != I_CCTRL + k && s->ctrl_key[k] == in) other = key_setting[k][2];
        if (other) snprintf(s->menu.message, sizeof s->menu.message, "%s is also %s", cin_label(in), other);
    }
}

/* a key for the item being bound (Esc keeps the old one, Delete leaves none) */
static int is_modifier(SDL_Scancode k)
{
    return k == SDL_SCANCODE_LSHIFT || k == SDL_SCANCODE_RSHIFT || k == SDL_SCANCODE_LCTRL || k == SDL_SCANCODE_RCTRL
        || k == SDL_SCANCODE_LALT || k == SDL_SCANCODE_RALT || k == SDL_SCANCODE_LGUI || k == SDL_SCANCODE_RGUI;
}

static void bind_key(sdl *s, SDL_Scancode k, SDL_Keymod mod)
{
    int id = s->binding, sel = id;
    if (id >= I_CONTROL && id < I_TURBOKEY && is_modifier(k)) return;   /* (a control: Shift, Ctrl or Alt waits for its key) */
#ifdef __SWITCH__
    if (id >= I_CBUTTON) return;                          /* (Switch: the controller's capture handles these) */
#endif
    s->binding = -1;
    if (id >= I_CBUTTON) {                                /* (a controller button: the keyboard keeps or clears it) */
#ifndef __SWITCH__
        if (id >= I_CBUTTON + CBUTTONS) return;
        if (k == SDL_SCANCODE_DELETE) bind_cbutton(s, id, CTRL_NONE);
        else if (k == SDL_SCANCODE_ESCAPE) build_page(s, PAGE_CBUTTONS, sel);
        else s->binding = id;
#endif
        return;
    }
    if (k == SDL_SCANCODE_ESCAPE) { build_page(s, PAGE_KEYS, sel); return; }
    if (k == SDL_SCANCODE_DELETE) k = SDL_SCANCODE_UNKNOWN;
    char setting[32];
    const char *other = NULL;
    if (id >= I_TURBOKEY) {
        int p = (id - I_TURBOKEY) / TURBOS, t = (id - I_TURBOKEY) % TURBOS;
        s->turbo_key[p][t] = k;
        snprintf(setting, sizeof setting, "pad%d.%s", p + 1, turbo_name[t]);
    } else if (id >= I_CONTROL) {
        if (id - I_CONTROL == K_MENU && k == SDL_SCANCODE_UNKNOWN) {
            build_page(s, PAGE_KEYS, sel);
            snprintf(s->menu.message, sizeof s->menu.message, "The menu needs a key");
            return;
        }
        s->key[id - I_CONTROL] = k;
        s->key_mod[id - I_CONTROL] = k == SDL_SCANCODE_UNKNOWN ? 0 : (mod & KMOD_SHIFT) ? KMOD_SHIFT : (mod & KMOD_CTRL) ? KMOD_CTRL
                                     : (mod & KMOD_ALT) ? KMOD_ALT : 0;
        snprintf(setting, sizeof setting, "%s", key_setting[id - I_CONTROL][0]);
    } else {
        int p = (id - I_PAD) / BUTTONS, b = (id - I_PAD) % BUTTONS;
        s->button_key[p][b] = k;
        snprintf(setting, sizeof setting, "pad%d.%s", p + 1, button_name[b]);
    }
    char name[64];
    if (id >= I_CONTROL && id < I_TURBOKEY) control_name(s, id - I_CONTROL, name, sizeof name);
    else snprintf(name, sizeof name, "%s", k == SDL_SCANCODE_UNKNOWN ? "" : SDL_GetScancodeName(k));
    mdrt_settings_set(s->set, setting, name);
    build_page(s, PAGE_KEYS, sel);
    for (int i = 0; i < s->menu.count && name[0]; i++)    /* the key's other use, if it has one */
        if (s->menu.items[i].id != id && s->menu.items[i].id >= I_PAD && !strcmp(s->menu.items[i].detail, name))
            other = s->menu.items[i].label;
    if (other) snprintf(s->menu.message, sizeof s->menu.message, "%s is also %s", name, other);
}

/* a choice that needs choosing twice (it ends the game in play) */
static int confirmed(sdl *s, int id, const char *what)
{
    if (s->confirm == id) { s->confirm = 0; return 1; }
    s->confirm = id;
    snprintf(s->menu.message, sizeof s->menu.message, "Choose it again to %s", what);
    return 0;
}

/* the browser's choice for the client's option s->pick: the client makes it one of the option's
 * (then chosen, as a change on the page is), or says why not */
static void picked(sdl *s, const char *path)
{
    char kept[1100], why[200] = "";
    kept_path(kept, sizeof kept, path);
    int k = s->o->options_pick ? s->o->options_pick(s->pick, kept, why, sizeof why, s->user) : -1;
    if (k < 0 || k >= s->o->options[s->pick].count) {
        put_text(s->menu.message, sizeof s->menu.message, why[0] ? why : "not one it takes", 0);
        s->confirm = 0;
        return;
    }
    option_changed(s, s->pick, k);
    build_page(s, PAGE_CLIENT, I_CBROWSE + s->pick);
    if (s->thread) snprintf(s->menu.message, sizeof s->menu.message, "From the next game: Reset");
}

static void act(sdl *s, int id)
{
    mdrt_menu_item *it = mdrt_menu_find(&s->menu, id);
    int running = s->thread != NULL;
    if (SDL_AtomicGet(&s->session) && id == I_RESET && s->o->net_reset) {   /* (the host's: the console reset for everyone) */
        if (!s->net || !mdrt_net_is_host(s->net)) { snprintf(s->menu.message, sizeof s->menu.message, "Only the host can reset"); return; }
        if (!confirmed(s, id, "reset for everyone")) return;
        SDL_AtomicSet(&s->net_reset, 1);
        close_menu(s);
        notice(s, "netplay: the console reset for everyone");
        return;
    }
    if (SDL_AtomicGet(&s->session) && s->o->net_states && id == I_LOAD && (!s->net || !mdrt_net_is_host(s->net))) {
        snprintf(s->menu.message, sizeof s->menu.message, "Only the host can load a state");
        return;
    }
    if (SDL_AtomicGet(&s->session) && (id == I_ROM || id == I_RESET || ((id == I_SAVE || id == I_LOAD) && !s->o->net_states) ||
                                       id == I_FM_CORE || id == I_FM_CHIP || id == I_ADAPTOR)) {
        if (id == I_FM_CORE || id == I_FM_CHIP || id == I_ADAPTOR) build_page(s, s->page, id);   /* (the choice as it was) */
        snprintf(s->menu.message, sizeof s->menu.message, "Not during netplay");
        return;
    }
    switch (id) {
    case I_RESUME: close_menu(s); return;
    case I_ROM:
        if (!s->dir[0]) {                                 /* the first time: the ROM's folder, or the working one */
            char cwd[1024];
            if (!get_cwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
            if (!s->rom) snprintf(s->dir, sizeof s->dir, "%s", cwd);
            else if (sep(s->rom_name[0]) || (s->rom_name[0] && s->rom_name[1] == ':')) snprintf(s->dir, sizeof s->dir, "%s", s->rom_name);
            else join(s->dir, sizeof s->dir, cwd, s->rom_name);
            if (s->rom) dir_up(s->dir);
        }
        build_page(s, PAGE_ROM, I_ENTRY);
        return;
    case I_RESET: if (confirmed(s, id, "reset")) restart(s, NULL); return;
    case I_SAVE: build_page(s, PAGE_SAVE, I_SLOT + s->slot); return;
    case I_LOAD: build_page(s, PAGE_LOAD, I_SLOT + s->slot); return;
        return;
    case I_FPS:
        s->show_fps = it->value;
        mdrt_settings_set_int(s->set, "general.show_fps", s->show_fps);
        s->fps_since = 0;
        return;
    case I_CSECTION:                                      /* another section of the client's lines */
        s->sec[(s->o->npages > 0 ? s->cpage : 0) % SECTIONS] = it->value;
        build_page(s, PAGE_CLIENT, I_CSECTION);
        return;
    case I_VIDEO: build_page(s, PAGE_VIDEO, I_UPSCALE); return;
    case I_NET: build_page(s, PAGE_NET, SDL_AtomicGet(&s->session) ? I_NET_LEAVE : I_NET_START); return;
    case I_NET_ROLE:
        s->net_role = it->value;
        mdrt_settings_set(s->set, "netplay.role", net_role_name[s->net_role]);
        build_page(s, PAGE_NET, I_NET_ROLE);
        return;
    case I_NET_ADDR:
        snprintf(s->net_addr, sizeof s->net_addr, "%s", it->detail);
        mdrt_settings_set(s->set, "netplay.address", s->net_addr);
        return;
    case I_NET_NAME:
        snprintf(s->net_name, sizeof s->net_name, "%.24s", it->detail);
        mdrt_settings_set(s->set, "netplay.name", s->net_name);
        return;
    case I_NET_PORT: {
        int port = atoi(it->detail);
        if (port < 1 || port > 65535) {
            snprintf(it->detail, sizeof it->detail, "%d", s->net_port);
            snprintf(s->menu.message, sizeof s->menu.message, "A port is 1 to 65535");
            return;
        }
        s->net_port = port;
        mdrt_settings_set_int(s->set, "netplay.port", port);
        return;
    }
    case I_NET_DELAY:
        s->net_delay = it->value;
        mdrt_settings_set_int(s->set, "netplay.delay", s->net_delay);
        return;
    case I_NET_HERE:
        s->net_here = it->value;
        mdrt_settings_set_int(s->set, "netplay.here", s->net_here);
        if (s->net_all <= s->net_here) { s->net_all = s->net_here + 1; mdrt_settings_set_int(s->set, "netplay.players", s->net_all); }
        build_page(s, PAGE_NET, I_NET_HERE);
        return;
    case I_NET_ALL:
        s->net_all = it->value;
        mdrt_settings_set_int(s->set, "netplay.players", s->net_all);
        if (s->net_here >= s->net_all) { s->net_here = s->net_all - 1; mdrt_settings_set_int(s->set, "netplay.here", s->net_here); }
        build_page(s, PAGE_NET, I_NET_ALL);
        return;
    case I_NET_START: net_begin(s); return;
    case I_NET_LEAVE:
        SDL_AtomicSet(&s->net_leave, 1);
        close_menu(s);
        notice(s, "netplay: leaving");
        return;
    case I_CAPTURE: build_page(s, PAGE_CAPTURE, s->replay ? I_CAP_REPLAY : I_CAP_RECORD); return;
    case I_CAP_REPLAY:                                    /* (saved while the menu stays) */
        snprintf(s->menu.message, sizeof s->menu.message, "%s", save_replay(s));
        return;
    case I_CAP_RECORD:
        if (s->rec) {
            record(s);
            build_page(s, PAGE_CAPTURE, I_CAP_RECORD);
            snprintf(s->menu.message, sizeof s->menu.message, "Saving the recording");
        } else if (running) { close_menu(s); record(s); }   /* (recording from the moment play goes on) */
        else snprintf(s->menu.message, sizeof s->menu.message, "No game is running");
        return;
    case I_CAP_SECONDS:
        s->replay = it->value;
        mdrt_settings_set_int(s->set, "capture.replay", replay_secs[s->replay]);
        capture_set(s);
        build_page(s, PAGE_CAPTURE, I_CAP_SECONDS);
        return;
    case I_CAP_GIFSCALE:
        s->gif_scale = it->value;
        mdrt_settings_set_int(s->set, "capture.gif_scale", s->gif_scale + 1);
        return;
    case I_SOUND: build_page(s, PAGE_SOUND, I_VOLUME); return;
    case I_OPTIONS: build_page(s, PAGE_OPTIONS, I_FAST); return;
#ifdef __SWITCH__
    case I_KEYS: build_page(s, PAGE_KEYS, I_CBUTTONS); return;
#else
    case I_KEYS: build_page(s, PAGE_KEYS, I_PAD); return;
#endif
    case I_PLAYERS: build_page(s, PAGE_PLAYERS, I_ADAPTOR); return;
    case I_CBUTTONS: build_page(s, PAGE_CBUTTONS, I_CBUTTON); return;
    case I_CSYSTEM: build_page(s, PAGE_CSYS, I_CCTRL + K_MENU); return;
    case I_ADAPTOR:
        s->adaptor = it->value;
        mdrt_settings_set(s->set, "input.adaptor", adaptor_name[s->adaptor]);
        build_page(s, PAGE_PLAYERS, I_ADAPTOR);
        if (running) snprintf(s->menu.message, sizeof s->menu.message, "From the next power on: Reset");
        return;
    case I_TURBO:
        s->turbo_rate = turbo_rates[it->value];
        mdrt_settings_set_int(s->set, "general.turbo_rate", s->turbo_rate);
        return;
    case I_DEADZONE:
        s->dead_zone = it->value;
        mdrt_settings_set_int(s->set, "controller.dead_zone", s->dead_zone);
        return;
    case I_QUIT: if (!running || confirmed(s, id, "quit")) request_quit(s); return;
    case I_BACK:
#ifdef __SWITCH__
        if (s->page == PAGE_CBUTTONS) { build_page(s, PAGE_KEYS, I_CBUTTONS); return; }
        if (s->page == PAGE_CSYS) { build_page(s, PAGE_KEYS, I_CSYSTEM); return; }
#else
        if (s->page == PAGE_CBUTTONS) { build_page(s, PAGE_PLAYERS, I_CBUTTONS); return; }
#endif
        build_page(s, PAGE_MAIN, s->page == PAGE_VIDEO ? I_VIDEO : s->page == PAGE_CAPTURE ? I_CAPTURE : s->page == PAGE_NET ? I_NET
                                 : s->page == PAGE_CLIENT ? I_CPAGE + s->cpage
                                 : s->page == PAGE_SOUND ? I_SOUND : s->page == PAGE_OPTIONS ? I_OPTIONS
                                 : s->page == PAGE_PLAYERS ? I_PLAYERS : s->page == PAGE_SAVE ? I_SAVE : s->page == PAGE_LOAD ? I_LOAD : I_KEYS);
        return;
    case I_UPSCALE:                                       /* (the frame is upscaled again when the menu closes) */
        s->upscale = it->value;
#ifdef __SWITCH__
        s->warm = 1;
#endif
        mdrt_settings_set(s->set, "video.upscaler", mdrt_upscale_name(s->upscale));
        return;
    case I_SCALE:
        s->scale = it->value;
#ifdef __SWITCH__
        s->warm = 1;
#endif
        mdrt_settings_set(s->set, "video.scale", scale_name[s->scale]);
        return;
    case I_ASPECT:
        s->aspect = it->value;
#ifdef __SWITCH__
        s->warm = 1;
#endif
        mdrt_settings_set(s->set, "video.aspect", aspect_name[s->aspect]);
        return;
#ifdef __SWITCH__
    case I_WIDESCREEN:                                    /* (made on the game thread between frames) */
        s->widescreen = it->value;
        s->warm = 1;
        mdrt_settings_set(s->set, "video.widescreen", widescreen_name[s->widescreen]);
        SDL_AtomicSet(&s->wide_want, s->widescreen ? MDRT_VDP_MAX_EXTRA : 0);
        return;
#endif
    case I_COLOURS: {                                     /* (the picture under the menu made again) */
        int old_curve = colours_curve[s->colours], new_curve;
        s->colours = it->value;
        new_curve = colours_curve[s->colours];
        mdrt_settings_set(s->set, "video.colours", colours_name[s->colours]);
        SDL_AtomicSet(&s->curve, new_curve);
        SDL_LockMutex(s->lock);
        if (old_curve != new_curve) {
            const uint8_t *conv = colour_conv[old_curve][new_curve];
            for (int y = 0; y < s->height; y++)
                for (int x = 0; x < s->width; x++) {
                    uint32_t p = s->picture[y * s->width + x];
                    s->picture[y * s->width + x] = 0xFF000000u | ((uint32_t)conv[(p >> 16) & 0xFF] << 16) |
                        ((uint32_t)conv[(p >> 8) & 0xFF] << 8) | conv[p & 0xFF];
                }
        }
        s->fresh = 1;
        SDL_UnlockMutex(s->lock);
        return;
    }
    case I_BLEND:                                         /* (these three: from when the menu closes) */
        s->blend = it->value;
        mdrt_settings_set(s->set, "video.blend", blend_name[s->blend]);
        return;
    case I_SCANLINES:
        s->scanlines = it->value;
#ifdef __SWITCH__
        s->warm = 1;
#endif
        mdrt_settings_set(s->set, "video.scanlines", scanlines_name[s->scanlines]);
        return;
    case I_MASK:
        s->mask = it->value;
#ifdef __SWITCH__
        s->warm = 1;
#endif
        mdrt_settings_set(s->set, "video.mask", mask_name[s->mask]);
        return;
#ifndef __SWITCH__
    case I_FULL: set_fullscreen(s, it->value); return;
#endif
    case I_VSYNC:
        s->vsync = it->value;
        set_vsync(s);
        mdrt_settings_set(s->set, "video.vsync", off_on[s->vsync]);
        return;
    case I_VOLUME:
        SDL_AtomicSet(&s->volume, it->value);
        mdrt_settings_set_int(s->set, "audio.volume", it->value);
        return;
    case I_MUTE:
        SDL_AtomicSet(&s->mute, it->value);
        mdrt_settings_set_int(s->set, "audio.mute", it->value);
        return;
    case I_FM_CORE: case I_FM_CHIP: {
        mdrt_menu_item *core = mdrt_menu_find(&s->menu, I_FM_CORE), *chip = mdrt_menu_find(&s->menu, I_FM_CHIP);
        s->cfg->fm_core = mdrt_fm_cores(core->value);
        s->cfg->fm_model = chip->value;
        mdrt_settings_set(s->set, "audio.fm_core", s->cfg->fm_core);
        mdrt_settings_set(s->set, "audio.fm_chip", chip_name[chip->value]);
        if (running) SDL_AtomicSet(&s->fm_want, 1 + core->value * 2 + chip->value);   /* (made between frames) */
        return;
    }
        return;
    case I_FAST:
        SDL_AtomicSet(&s->fast_speed, fast_speeds[it->value]);
        mdrt_settings_set_int(s->set, "general.fast_forward", fast_speeds[it->value]);
        return;
    case I_UP:
        dir_up(s->page == PAGE_PICK ? s->pick_dir : s->dir);
        build_page(s, s->page, I_UP);
        return;
    case I_USE: picked(s, s->pick_dir); return;
    default: break;
    }
    if (id >= I_ENTRY && id - I_ENTRY < s->nentries) {
        char path[2048], *dir = s->page == PAGE_PICK ? s->pick_dir : s->dir;
        const char *name = s->entries[id - I_ENTRY];
        size_t n = strlen(name);
        join(path, sizeof path, dir, name);
        if (sep(name[n - 1])) {                           /* a folder: into it */
            path[strlen(path) - 1] = 0;
            put_text(dir, s->page == PAGE_PICK ? sizeof s->pick_dir : sizeof s->dir, path, 0);
            build_page(s, s->page, s->page == PAGE_PICK && s->o->options[s->pick].browse->folders ? I_USE : I_ENTRY);
            return;
        }
        if (s->page == PAGE_PICK) { picked(s, path); return; }
        const char *why = try_rom(s, path, 0);
        if (why) { snprintf(s->menu.message, sizeof s->menu.message, "%s", why); s->confirm = 0; return; }
        if (running && !confirmed(s, id, "start the game with it")) return;
        restart(s, path);
    } else if (id == I_SLOT && s->page == PAGE_LOAD) {       /* the Autosave: from it */
        close_menu(s);
        ask_load(s, 0);
    } else if (id > I_SLOT && id <= I_SLOT + SLOT_COUNT) {     /* a save slot: into it, or from it */
        s->slot = id - I_SLOT;
        mdrt_settings_set_int(s->set, "general.slot", s->slot);
        int saving = s->page == PAGE_SAVE;
        close_menu(s);
        if (saving) ask_save(s, s->slot);
        else ask_load(s, s->slot);
    } else if (id >= I_PLAYER && id < I_PLAYER + MDRT_PADS) {   /* a player's controller */
        char k[32];
        s->player_ctrl[id - I_PLAYER] = it->value;
        snprintf(k, sizeof k, "player%d.controller", id - I_PLAYER + 1);
        mdrt_settings_set_int(s->set, k, it->value);
    } else if (id >= I_CBROWSE && id < I_CBROWSE + s->o->noptions && s->opt_values && s->o->options[id - I_CBROWSE].browse) {   /* a browsed option: the browser */
        const mdrt_sdl_option *op = &s->o->options[s->pick = id - I_CBROWSE];
        char cwd[1024];
        struct stat st;
        if (!get_cwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
        snprintf(s->pick_dir, sizeof s->pick_dir, "%s", cwd);
        const char *bd = op->browse ? op->browse->dir : NULL;
        if (bd && *bd) {
            char there[2048];
            if (sep(bd[0]) || (bd[0] && bd[1] == ':')) snprintf(there, sizeof there, "%s", bd);
            else join(there, sizeof there, cwd, bd);
            if (!stat(there, &st) && S_ISDIR(st.st_mode)) put_text(s->pick_dir, sizeof s->pick_dir, there, 0);
        }
        build_page(s, PAGE_PICK, I_ENTRY);
    } else if (id >= I_CPAGE && id < I_CPAGE + client_pages(s) && s->opt_values) {   /* a page of the client's options */
        s->cpage = id - I_CPAGE;
        build_page(s, PAGE_CLIENT, I_COPTION + client_page(s, s->cpage).first);
    } else if (id >= I_COPTION && id < I_COPTION + s->o->noptions && s->opt_values) {   /* one of the client's options */
        if (option_changed(s, id - I_COPTION, it->value) || s->o->options_text) build_page(s, PAGE_CLIENT, id);
        if (running) snprintf(s->menu.message, sizeof s->menu.message, "From the next game: Reset");
    } else if (id >= I_CBUTTON && id < I_CBUTTON + CBUTTONS) {   /* a controller button to change */
        s->binding = id;
#ifdef __SWITCH__
        snprintf(s->menu.message, sizeof s->menu.message, "Press a button for %s", it->label);
#else
        snprintf(s->menu.message, sizeof s->menu.message, "Press a controller's button for %s", it->label);
#endif
    } else if (id >= I_CCTRL && id < I_CCTRL + K_COUNT) { /* (Switch) a system control's controller button */
        s->binding = id;
        snprintf(s->menu.message, sizeof s->menu.message, "Press a button for %s", it->label);
    } else if (id >= I_PAD && id < I_ENTRY) {             /* a key to change */
        s->binding = id;
        snprintf(s->menu.message, sizeof s->menu.message, "Press a key for %s (Esc: keep, Delete: none)", it->label);
    }
}

/* Switch: open the software keyboard when a text field starts, and stop it when the field ends */
static void text_input_sync(sdl *s)
{
#ifdef __SWITCH__
    int e = s->menu_open && s->menu.editing >= 0 ? s->menu.editing : -1;
    if (e == s->text_editing) return;
    if (s->text_editing >= 0) SDL_StopTextInput();
    s->text_editing = e;
    if (e >= 0) {
        if (e < s->menu.count) s->menu.items[e].detail[0] = 0;   /* (the system keyboard sends the whole field) */
        s->redraw = 1;
        SDL_StartTextInput();
    }
#else
    (void)s;
#endif
}

static void menu_input(sdl *s, int in)
{
    int id = mdrt_menu_input(&s->menu, in);
    if (s->confirm && id != s->confirm) { s->confirm = 0; s->menu.message[0] = 0; }   /* (not chosen again) */
    if (s->page == PAGE_SAVE || s->page == PAGE_LOAD) slot_picture(s);
    if (id == MDRT_MENU_CLOSE) {
        if (s->page == PAGE_ROM) build_page(s, PAGE_MAIN, I_ROM);
        else if (s->page == PAGE_PICK) build_page(s, PAGE_CLIENT, I_CBROWSE + s->pick);
        else if (s->page != PAGE_MAIN) act(s, I_BACK);   /* (the controller buttons' page: back to Players) */
        else if (s->thread) close_menu(s);
    } else if (id >= 0) act(s, id);
    text_input_sync(s);
    s->redraw = 1;
}

/* ---- keys and controllers ------------------------------------------------------------------------ */

/* a system control chosen by its key or controller button */
static void control_action(sdl *s, int a)
{
    if (SDL_AtomicGet(&s->session) && (a == K_PAUSE || a == K_SLOW || a == K_STEP)) { notice(s, "not during netplay"); return; }
    switch (a) {
    case K_MENU: open_menu(s, PAGE_MAIN, I_RESUME); break;
    case K_PAUSE:
        SDL_AtomicSet(&s->paused, !SDL_AtomicGet(&s->paused));
        s->notice_until = 0;
        title_now(s);
        break;
    case K_SLOW:
        SDL_AtomicSet(&s->slow, !SDL_AtomicGet(&s->slow));
        notice(s, SDL_AtomicGet(&s->slow) ? "slow motion" : "full speed");
        break;
    case K_STEP: if (SDL_AtomicGet(&s->paused)) SDL_AtomicSet(&s->step, 1); break;
    case K_SHOT: screenshot(s); break;
    case K_REPLAY: (void)save_replay(s); break;
    case K_RECORD: record(s); break;
    case K_VOL_DOWN: case K_VOL_UP:
        SDL_AtomicSet(&s->volume, clamp(SDL_AtomicGet(&s->volume) + (a == K_VOL_UP ? VOLUME_STEP : -VOLUME_STEP), 0, 100));
        mdrt_settings_set_int(s->set, "audio.volume", SDL_AtomicGet(&s->volume));
        volume_notice(s);
        break;
    case K_MUTE:
        SDL_AtomicSet(&s->mute, !SDL_AtomicGet(&s->mute));
        mdrt_settings_set_int(s->set, "audio.mute", SDL_AtomicGet(&s->mute));
        volume_notice(s);
        break;
    default: break;
    }
}

/* a controller input pressed for a system control (the menu first when one input has two uses) */
static void ctrl_action(sdl *s, int in)
{
    if (in == CTRL_NONE) return;
    if (s->ctrl_key[K_MENU] == in) { control_action(s, K_MENU); return; }
    for (int k = 0; k < K_COUNT; k++)
        if (k != K_MENU && s->ctrl_key[k] == in) { control_action(s, k); return; }
}

static void key_pressed(sdl *s, SDL_Scancode k, SDL_Keymod mod, int repeat)
{
#ifndef __SWITCH__
    if (k == SDL_SCANCODE_RETURN && (mod & KMOD_ALT)) { if (!repeat) set_fullscreen(s, !is_fullscreen(s)); return; }
#endif
    if (s->menu_open) {
        if (s->binding >= 0) { if (!repeat) bind_key(s, k, mod); s->redraw = 1; return; }
        if (s->menu.editing >= 0) {                       /* (a field: its text comes as SDL_TEXTINPUT) */
            if (k == SDL_SCANCODE_BACKSPACE) mdrt_menu_erase(&s->menu);
            else if ((k == SDL_SCANCODE_RETURN || k == SDL_SCANCODE_KP_ENTER) && !repeat) menu_input(s, MDRT_MENU_OK);
            else if (k == SDL_SCANCODE_ESCAPE && !repeat) menu_input(s, MDRT_MENU_BACK);
            else if (k == SDL_SCANCODE_V && (mod & (KMOD_CTRL | KMOD_GUI))) {
                char *clip = SDL_GetClipboardText();
                if (clip) { mdrt_menu_type(&s->menu, clip); SDL_free(clip); }
            }
            s->redraw = 1;
            return;
        }
        int in = k == SDL_SCANCODE_UP ? MDRT_MENU_UP : k == SDL_SCANCODE_DOWN ? MDRT_MENU_DOWN :
                 k == SDL_SCANCODE_LEFT ? MDRT_MENU_LEFT : k == SDL_SCANCODE_RIGHT ? MDRT_MENU_RIGHT :
                 k == SDL_SCANCODE_RETURN || k == SDL_SCANCODE_KP_ENTER || k == SDL_SCANCODE_SPACE ? MDRT_MENU_OK :
                 k == SDL_SCANCODE_ESCAPE || k == SDL_SCANCODE_BACKSPACE || k == s->key[K_MENU] ? MDRT_MENU_BACK : -1;
        if (in == MDRT_MENU_OK || in == MDRT_MENU_BACK) { if (repeat) return; }
        if (in >= 0) menu_input(s, in);
        return;
    }
    if (repeat) return;
    int a = K_COUNT, held_mods = mod & (KMOD_SHIFT | KMOD_CTRL | KMOD_ALT);
    for (int i = 0; i < K_COUNT && a == K_COUNT; i++)     /* a control with its Shift, Ctrl or Alt held first */
        if (s->key[i] == k && k != SDL_SCANCODE_UNKNOWN && s->key_mod[i] && (held_mods & s->key_mod[i])) a = i;
    for (int i = 0; i < K_COUNT && a == K_COUNT; i++)
        if (s->key[i] == k && k != SDL_SCANCODE_UNKNOWN && !s->key_mod[i]) a = i;
    control_action(s, a);
}

#ifdef __SWITCH__
/* a button that a binding takes: any controller button but the d-pad (the directions stay as they are) */
static int bindable_button(int b)
{
    return b > SDL_CONTROLLER_BUTTON_INVALID && b < SDL_CONTROLLER_BUTTON_MAX
        && !(b >= SDL_CONTROLLER_BUTTON_DPAD_UP && b <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
}

/* Switch: an input while an item is bound: the press is kept, then A keeps it, B cancels, X clears it */
static void capture_pressed(sdl *s, int in)
{
    if (s->binding < 0) return;
    if (s->capture == CTRL_NONE) {
        if (!cin_trigger(in) && !bindable_button(in)) return;
        s->capture = in;
        snprintf(s->menu.message, sizeof s->menu.message, "Use %s?  A: keep  B: cancel  X: clear", cin_label(in));
        return;
    }
    int id = s->binding;
    if (in == SDL_CONTROLLER_BUTTON_B) bind_cbutton(s, id, s->capture);           /* (Switch's A: keep) */
    else if (in == SDL_CONTROLLER_BUTTON_A) { s->binding = -1; s->capture = CTRL_NONE; build_page(s, s->page, id); }   /* (Switch's B: cancel) */
    else if (in == SDL_CONTROLLER_BUTTON_Y) bind_cbutton(s, id, CTRL_NONE);      /* (Switch's X: clear) */
    s->redraw = 1;
}
#endif

/* a controller's button: the menu's moves while it is open; the menu control (Switch) or Back / Guide opens it */
static void pad_pressed(sdl *s, SDL_GameControllerButton b, SDL_JoystickID id)
{
    int p1 = ctrl_is_p1(s, id);
    if (!s->menu_open) {
#ifdef __SWITCH__
        if (p1) ctrl_action(s, (int)b);               /* (player 1's controller: the menu and the other controls) */
#else
        (void)p1;
        if (b == SDL_CONTROLLER_BUTTON_BACK || b == SDL_CONTROLLER_BUTTON_GUIDE) open_menu(s, PAGE_MAIN, I_RESUME);
#endif
        return;
    }
#ifdef __SWITCH__
    if (s->binding >= 0) { if (p1) capture_pressed(s, (int)b); s->redraw = 1; return; }
#else
    if (s->binding >= I_CBUTTON && s->binding < I_CBUTTON + CBUTTONS) { bind_cbutton(s, s->binding, (int)b); s->redraw = 1; return; }
    if (s->binding >= 0) return;
#endif
    /* SDL's A is the Switch's bottom button (B); its B is the right button (A) */
#ifdef __SWITCH__
    const SDL_GameControllerButton okb = SDL_CONTROLLER_BUTTON_B, backb = SDL_CONTROLLER_BUTTON_A;
#else
    const SDL_GameControllerButton okb = SDL_CONTROLLER_BUTTON_A, backb = SDL_CONTROLLER_BUTTON_B;
#endif
    int in = b == SDL_CONTROLLER_BUTTON_DPAD_UP ? MDRT_MENU_UP : b == SDL_CONTROLLER_BUTTON_DPAD_DOWN ? MDRT_MENU_DOWN :
             b == SDL_CONTROLLER_BUTTON_DPAD_LEFT ? MDRT_MENU_LEFT : b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT ? MDRT_MENU_RIGHT :
             b == okb || b == SDL_CONTROLLER_BUTTON_START ? MDRT_MENU_OK :
             b == backb || b == SDL_CONTROLLER_BUTTON_BACK || b == SDL_CONTROLLER_BUTTON_GUIDE ? MDRT_MENU_BACK : -1;
    if (in >= 0) menu_input(s, in);
}

/* Switch: a trigger axis (ZL, ZR) is a button's press when it passes half */
static void pad_axis(sdl *s, Uint8 axis, int value, SDL_JoystickID id)
{
#ifdef __SWITCH__
    int n = axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? 0 : axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT ? 1 : -1;
    if (n < 0 || !ctrl_is_p1(s, id)) return;
    int down = value > 16384;
    if (down == s->trig[n]) return;
    s->trig[n] = down;
    if (!down) return;
    if (s->menu_open) {
        if (s->binding >= 0) { capture_pressed(s, n ? CTRL_ZR : CTRL_ZL); s->redraw = 1; }
    } else ctrl_action(s, n ? CTRL_ZR : CTRL_ZL);
#else
    (void)s; (void)axis; (void)value; (void)id;
#endif
}

/* a control's key held (with its Shift, Ctrl or Alt) */
static int control_held(sdl *s, int c)
{
    return s->key[c] != SDL_SCANCODE_UNKNOWN && s->down[s->key[c]] && (!s->key_mod[c] || (SDL_GetModState() & s->key_mod[c]));
}

/* player 1's controller holds the input for a system control (not while the menu is open) */
static int ctrl_held(sdl *s, int c)
{
    if (s->menu_open) return 0;
    SDL_GameController *p1 = player_ctrl(s, 0);
    return p1 && cin_held(p1, s->ctrl_key[c]);
}

static void read_buttons(sdl *s)
{
    int turbo_on = (int)(SDL_GetTicks() * (Uint32)s->turbo_rate * 2 / 1000) % 2 == 0;   /* (pressed half the time) */
    for (int p = 0; p < MDRT_PADS; p++) {
        uint16_t b = 0, pad = 0;
        for (int i = 0; i < BUTTONS; i++) {
            SDL_Scancode k = s->button_key[p][i];
            if (k != SDL_SCANCODE_UNKNOWN && s->down[k]) b |= button_bit[i];
        }
        for (int t = 0; t < TURBOS && turbo_on; t++) {
            SDL_Scancode k = s->turbo_key[p][t];
            if (k != SDL_SCANCODE_UNKNOWN && s->down[k]) b |= turbo_bit[t];
        }
        SDL_GameController *c = player_ctrl(s, p);
        if (c) pad = ctrl_buttons(s, c, turbo_on);
        s->pad_ignore[p] &= pad;                          /* (let go: counted again) */
        b |= pad & ~s->pad_ignore[p];
        SDL_AtomicSet(&s->buttons[p], s->menu_open ? 0 : b);
    }
    int session = SDL_AtomicGet(&s->session);              /* (netplay: neither) */
    SDL_AtomicSet(&s->rewind, !session && (control_held(s, K_REWIND) || ctrl_held(s, K_REWIND)));
    SDL_AtomicSet(&s->fast, !session && (control_held(s, K_FAST) || ctrl_held(s, K_FAST)));
}

/* ---- the picture ------------------------------------------------------------------------------- */

/* a small renderer interface: SDL's renderer and textures on the desktop, the GLES2 renderer on
 * the Switch (native/switch_gles.c) */
#ifdef __SWITCH__
static int gles_blend(int mode)
{
    switch (mode) {
    case SDL_BLENDMODE_BLEND: return SWGL_BLEND_BLEND;
    case SDL_BLENDMODE_MOD: return SWGL_BLEND_MOD;
    case SDL_BLENDMODE_ADD: return SWGL_BLEND_ADD;
    default: return SWGL_BLEND_NONE;
    }
}
#endif
static sdl_tex *tex_create(sdl *s, int w, int h, int target, int blend, int linear)
{
#ifdef __SWITCH__
    return swgl_texture_create(s->ren, w, h, target, gles_blend(blend), linear ? SWGL_FILTER_LINEAR : SWGL_FILTER_NEAREST);
#else
    SDL_Texture *t = SDL_CreateTexture(s->ren, SDL_PIXELFORMAT_ARGB8888, target ? SDL_TEXTUREACCESS_TARGET : SDL_TEXTUREACCESS_STREAMING, w, h);
    if (t) {
        SDL_SetTextureBlendMode(t, (SDL_BlendMode)blend);
        SDL_SetTextureScaleMode(t, linear ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
    }
    return t;
#endif
}
static void tex_destroy(sdl *s, sdl_tex *t)
{
#ifdef __SWITCH__
    swgl_texture_destroy(s->ren, t);
#else
    (void)s;
    SDL_DestroyTexture(t);
#endif
}
static sdl_tex *tex_cache_ready(sdl *s, tex_cache_entry *cache, int n, int w, int h, int target, int linear)
{
    for (int i = 0; i < n; i++)
        if (cache[i].tex && cache[i].w == w && cache[i].h == h) return cache[i].tex;
    int slot = 0;
    for (int i = 0; i < n; i++) if (!cache[i].tex) { slot = i; break; }
    if (cache[slot].tex) { tex_destroy(s, cache[slot].tex); cache[slot].tex = NULL; }
    cache[slot].tex = tex_create(s, w, h, target, SDL_BLENDMODE_NONE, linear);
    if (!cache[slot].tex) { cache[slot].w = cache[slot].h = 0; return NULL; }
    cache[slot].w = w;
    cache[slot].h = h;
    return cache[slot].tex;
}
static void tex_update(sdl *s, sdl_tex *t, const SDL_Rect *r, const void *px, int pitch)
{
#ifdef __SWITCH__
    int x = 0, y = 0, w = 0, h = 0;
    if (r) { x = r->x; y = r->y; w = r->w; h = r->h; }
    swgl_texture_update(s->ren, t, x, y, w, h, px, pitch);
#else
    (void)s;
    SDL_UpdateTexture(t, r, px, pitch);
#endif
}
static void tex_blend(sdl_tex *t, int blend)
{
#ifdef __SWITCH__
    swgl_texture_set_blend(t, gles_blend(blend));
#else
    SDL_SetTextureBlendMode(t, (SDL_BlendMode)blend);
#endif
}
static void tex_filter(sdl_tex *t, int linear)
{
#ifdef __SWITCH__
    swgl_texture_set_filter(t, linear ? SWGL_FILTER_LINEAR : SWGL_FILTER_NEAREST);
#else
    SDL_SetTextureScaleMode(t, linear ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
}
static void tex_mod(sdl_tex *t, int r, int g, int b)
{
#ifdef __SWITCH__
    swgl_texture_set_mod(t, r, g, b);
#else
    SDL_SetTextureColorMod(t, (Uint8)r, (Uint8)g, (Uint8)b);
#endif
}
static void ren_output_size(sdl *s, int *w, int *h)
{
#ifdef __SWITCH__
    swgl_output_size(s->ren, w, h);
#else
    SDL_GetRendererOutputSize(s->ren, w, h);
#endif
}
static void ren_clear(sdl *s)
{
#ifdef __SWITCH__
    swgl_clear(s->ren);
#else
    SDL_SetRenderDrawColor(s->ren, 0, 0, 0, 255);
    SDL_RenderClear(s->ren);
#endif
}
static void ren_target(sdl *s, sdl_tex *t)
{
#ifdef __SWITCH__
    swgl_bind_target(s->ren, t);
#else
    SDL_SetRenderTarget(s->ren, t);
#endif
}
static void ren_copy(sdl *s, sdl_tex *t, const SDL_Rect *src, const SDL_Rect *dst)
{
#ifdef __SWITCH__
    swgl_draw(s->ren, t, src ? src->x : 0, src ? src->y : 0, src ? src->w : 0, src ? src->h : 0,
              dst ? dst->x : 0, dst ? dst->y : 0, dst ? dst->w : 0, dst ? dst->h : 0);
#else
    SDL_RenderCopy(s->ren, t, src, dst);
#endif
}
static void ren_present(sdl *s)
{
#ifdef __SWITCH__
    swgl_present(s->ren);
#else
    SDL_RenderPresent(s->ren);
#endif
}

/* room for the game's frame taken out and blended */
static int frame_ready(sdl *s)
{
    if (!s->frame) s->frame = malloc(PIC_W * PIC_H * sizeof *s->frame);
    if (!s->blended) s->blended = malloc(PIC_W * PIC_H * sizeof *s->blended);
    return s->frame && s->blended;
}

/* room for the upscaled frame at factor f (the buffers once, at the largest; a texture for f) */
static int big_ready(sdl *s, int f)
{
    if (!s->big) s->big = malloc(PIC_W * PIC_H * 16 * sizeof *s->big);
    if (!s->big_scratch) s->big_scratch = malloc(PIC_W * PIC_H * 4 * sizeof *s->big_scratch);
    if (s->big_tex && s->big_f != f) { tex_destroy(s, s->big_tex); s->big_tex = NULL; }
    if (!s->big_tex) s->big_tex = tex_create(s, PIC_W * f, PIC_H * f, 0, SDL_BLENDMODE_NONE, 0);
    s->big_f = f;
    return s->big && s->big_scratch && s->big_tex;
}

#ifdef __SWITCH__
/* the GPU upscaler for an upscale method (SWGL_UP_NONE: not on the GPU) */
static int gpu_method(int method)
{
    switch (method) {
    case MDRT_UPSCALE_SCALE2X: return SWGL_UP_SCALE2X;
    case MDRT_UPSCALE_SCALE3X: return SWGL_UP_SCALE3X;
    case MDRT_UPSCALE_MMPX2X: return SWGL_UP_MMPX2X;
    case MDRT_UPSCALE_MMPX4X: return SWGL_UP_MMPX4X;
    case MDRT_UPSCALE_XBR2X: return SWGL_UP_XBR2X;
    case MDRT_UPSCALE_XBR3X: return SWGL_UP_XBR3X;
    case MDRT_UPSCALE_XBR4X: return SWGL_UP_XBR4X;
    }
    return SWGL_UP_NONE;
}

/* room for the GPU upscaler's output (w x h times its factor) and, for MMPX 4x, its 2x halfway */
static int gpu_ready(sdl *s, int method, int w, int h)
{
    int f = mdrt_upscale_factor(method);
    s->gpu_tex = tex_cache_ready(s, s->gpu_cache, TEX_CACHE_SLOTS, w * f, h * f, 1, 0);
    if (!s->gpu_tex) return 0;
    if (method == MDRT_UPSCALE_MMPX4X) {
        s->gpu_mid = tex_cache_ready(s, s->gpu_mid_cache, TEX_CACHE_SLOTS, w * 2, h * 2, 1, 0);
        if (!s->gpu_mid) return 0;
    }
    return 1;
}
#endif

/* the scanlines and mask for a picture of cols x lines shown w x h (made again when either changes) */
static sdl_tex *tube_ready(sdl *s, int w, int h, int cols, int lines)
{
    for (int i = 0; i < TEX_CACHE_SLOTS; i++) {
        tube_cache_entry *e = &s->tube_cache[i];
        if (e->tex && e->w == w && e->h == h && e->cols == cols && e->lines == lines
            && e->scan == s->scanlines && e->mask == s->mask) return e->tex;
    }
    tube_cache_entry *slot = &s->tube_cache[0];
    for (int i = 0; i < TEX_CACHE_SLOTS; i++)
        if (!s->tube_cache[i].tex) { slot = &s->tube_cache[i]; break; }
    if (slot->tex) { tex_destroy(s, slot->tex); slot->tex = NULL; }
    uint32_t *px = w > 0 && h > 0 ? malloc((size_t)w * (size_t)h * sizeof *px) : NULL;
    if (px) {
        mdrt_look_overlay(s->scanlines, s->mask, w, h, cols, lines, px, w);
        slot->tex = tex_create(s, w, h, 0, SDL_BLENDMODE_MOD, 0);
        if (slot->tex) tex_update(s, slot->tex, NULL, px, w * 4);
    }
    free(px);
    if (!slot->tex) { slot->w = slot->h = slot->cols = slot->lines = slot->scan = slot->mask = 0; return NULL; }
    slot->w = w; slot->h = h; slot->cols = cols; slot->lines = lines;
    slot->scan = s->scanlines; slot->mask = s->mask;
    return slot->tex;
}

/* frames a second at the top right of the picture (dst: where it is, cols x lines its own size),
 * in the menu's font at the picture's scale: the frames the game made over the last half second */
static void fps_draw(sdl *s, const SDL_Rect *dst, int cols, int lines)
{
    uint32_t now = SDL_GetTicks();
    int made = SDL_AtomicGet(&s->frames_made);
    if (!s->fps_since || now - s->fps_since > 4000) {     /* (from the start, or after a pause: anew) */
        s->fps_since = now;
        s->fps_frames = made;
        s->fps_tenths = -1;
    } else if (now - s->fps_since >= 2000) {               /* (two seconds: a steadier reading) */
        s->fps_tenths = (int)((int64_t)(made - s->fps_frames) * 10000 / (int64_t)(now - s->fps_since));
        s->fps_since = now;
        s->fps_frames = made;
    }
    if (s->fps_tenths < 0 || cols <= 0 || lines <= 0) return;
    char text[24];
    snprintf(text, sizeof text, "%d.%d FPS", s->fps_tenths / 10, s->fps_tenths % 10);
    const uint32_t clear = 0x01000000u;                   /* (not a colour the font draws) */
    for (int i = 0; i < FPS_W * FPS_H; i++) s->fps_px[i] = clear;
    int tw = mdrt_menu_text(s->fps_px, FPS_W, FPS_H, FPS_W, 0, 0, text, 0xFFFFFF) + 1;   /* (and its shadow) */
    for (int i = 0; i < FPS_W * FPS_H; i++) s->fps_px[i] = s->fps_px[i] == clear ? 0 : 0xFF000000u | s->fps_px[i];
    if (!s->fps_tex) s->fps_tex = tex_create(s, FPS_W, FPS_H, 0, SDL_BLENDMODE_BLEND, 0);
    if (!s->fps_tex) return;
    tex_update(s, s->fps_tex, NULL, s->fps_px, FPS_W * 4);
    tex_filter(s->fps_tex, 0);
    if (tw > FPS_W) tw = FPS_W;
    SDL_Rect src = { 0, 0, tw, FPS_H - 1 };
    SDL_Rect to = { dst->x + dst->w - (tw + 3) * dst->w / cols, dst->y + 3 * dst->h / lines, tw * dst->w / cols, (FPS_H - 1) * dst->h / lines };
    ren_copy(s, s->fps_tex, &src, &to);
}

/* a line over the bottom of the game's picture for ms milliseconds (the window's thread) */
static void say(sdl *s, uint32_t ms, const char *fmt, const char *arg)
{
    snprintf(s->say, sizeof s->say, fmt, arg);
    s->say_until = SDL_GetTicks() + ms;
    s->say_drawn = 0;
    s->redraw = 1;
}

/* the line said, on a dark band across the picture's bottom row (dst: where the picture is, cols x
 * lines its own size), in the menu's font at the picture's scale */
static void say_draw(sdl *s, const SDL_Rect *dst, int cols, int lines)
{
    if (!s->say_until) return;
    if (SDL_GetTicks() >= s->say_until) { s->say_until = 0; s->redraw = 1; return; }
    if (cols <= 0 || lines <= 0 || cols > SAY_W) return;
    if (!s->say_drawn) {
        const uint32_t clear = 0x01000000u;
        for (int i = 0; i < SAY_W * SAY_H; i++) s->say_px[i] = clear;
        int tw = (int)strlen(s->say) * MDRT_MENU_CELL_W, x = (cols - tw) / 2;
        mdrt_menu_text(s->say_px, cols, SAY_H, SAY_W, x > 2 ? x : 2, 1, s->say, 0xFFE070);
        for (int i = 0; i < SAY_W * SAY_H; i++) s->say_px[i] = s->say_px[i] == clear ? 0xB0000000u : 0xFF000000u | s->say_px[i];
        if (!s->say_tex) s->say_tex = tex_create(s, SAY_W, SAY_H, 0, SDL_BLENDMODE_BLEND, 0);
        if (!s->say_tex) return;
        tex_update(s, s->say_tex, NULL, s->say_px, SAY_W * 4);
        tex_filter(s->say_tex, 0);
        s->say_drawn = 1;
    }
    SDL_Rect src = { 0, 0, cols, SAY_H }, to = { dst->x, dst->y + dst->h - SAY_H * dst->h / lines, dst->w, SAY_H * dst->h / lines };
    ren_copy(s, s->say_tex, &src, &to);
}

#ifdef __SWITCH__
/* make the cached textures for a 320-wide and a 400-wide picture ahead of time, so the first
 * frame of a width change does not make its GL resources in the window's draw */
static void warm_ready(sdl *s)
{
    if (!s->ren || !s->targets) return;
    int ww = 0, wh = 0;
    ren_output_size(s, &ww, &wh);
    if (ww <= 0 || wh <= 0) return;
    int method = s->upscale;
    int f = mdrt_upscale_factor(method);
    int gpu_m = gpu_method(method);
    int gpu_up = gpu_m && swgl_upscale_supported(s->ren, gpu_m);
    int tube = mdrt_look_tube(s->scanlines, s->mask);
    int lines = s->cfg && s->cfg->pal ? 240 : 224;
    int widths[2] = { 320, MDRT_VDP_MAX_WIDTH };
    for (int i = 0; i < 2; i++) {
        if (i == 1 && !s->widescreen) break;
        int cols = widths[i];
        if (method && gpu_up && !gpu_ready(s, method, cols, lines)) continue;
        if (method && !gpu_up && !big_ready(s, f)) continue;
        int w = method ? cols * f : cols, h = method ? lines * f : lines;
        int aspect = cols > 320 ? MDRT_ASPECT_SQUARE : s->aspect;
        mdrt_view v = mdrt_view_place(ww, wh, w, h, s->scale, aspect);
        if (s->scale == MDRT_SCALE_SHARP && v.prescale > 1)
            tex_cache_ready(s, s->pre_cache, TEX_CACHE_SLOTS, w * v.prescale, h * v.prescale, 1, 1);
        if (tube) tube_ready(s, v.w, v.h, cols, lines);
    }
}
#endif

/* the game's frame through the looks: blended, upscaled, scaled to the window, then the tube's
 * scanlines and mask multiplied in and the picture added again at their lift (the menu: as it is) */
static void draw(sdl *s)
{
#ifdef __SWITCH__
    if (s->warm) { s->warm = 0; warm_ready(s); }
#endif
    uint64_t perf_t0 = s->plog ? SDL_GetPerformanceCounter() : 0;
    int game = !s->menu_open, method = game ? s->upscale : MDRT_UPSCALE_OFF, blend = game ? s->blend : MDRT_BLEND_OFF;
    int tube = game && mdrt_look_tube(s->scanlines, s->mask);
    if ((method || blend) && !frame_ready(s)) method = blend = 0;
    int f = mdrt_upscale_factor(method);
#ifdef __SWITCH__
    int gpu_m = gpu_method(method);
    int gpu_up = gpu_m && swgl_upscale_supported(s->ren, gpu_m);
#else
    int gpu_up = 0;
#endif
    if (method && !gpu_up && !big_ready(s, f)) { method = MDRT_UPSCALE_OFF; f = 1; }
    int work = method || blend;
    SDL_LockMutex(s->lock);
    int fresh = s->fresh, w = s->width, h = s->height;
#ifdef __SWITCH__
    int draw_seq = fresh ? SDL_AtomicGet(&s->present_seq) : 0;   /* (the frame this draw takes) */
#endif
    if (s->menu_open && (fresh || s->redraw)) {          /* the menu over the picture as it stands */
        if (!w) { w = 320; h = 224; memset(s->menu_px, 0, sizeof s->menu_px); }
        else for (int y = 0; y < h; y++) memcpy(s->menu_px + y * w, s->picture + y * w, (size_t)w * 4);
    } else if (fresh && work) {                           /* (taken, then worked on outside the lock) */
        for (int y = 0; y < h; y++) memcpy(s->frame + y * w, s->picture + y * w, (size_t)w * 4);
    } else if (fresh && w > 0 && h > 0) {
        SDL_Rect r = { 0, 0, w, h };
        tex_update(s, s->tex, &r, s->picture, w * 4);
    }
    s->fresh = 0;
    SDL_UnlockMutex(s->lock);
    uint64_t perf_lock = s->plog ? SDL_GetPerformanceCounter() : 0;
    if (s->say_until && SDL_GetTicks() >= s->say_until) { s->say_until = 0; s->redraw = 1; }
    if ((!fresh && !s->redraw) || (!w && !s->menu_open)) return;
    if (s->plog) { s->plog->full_seq++; if (!fresh) s->plog->nf_seq++; }
    sdl_tex *tex = s->tex;
    int cols = w, lines = h;                              /* (the picture's own size, for the scanlines) */
    if (s->menu_open) {
        if (!w) { w = 320; h = 224; }
        mdrt_menu_draw(&s->menu, s->menu_px, w, h, w);
        SDL_Rect r = { 0, 0, w, h };
        tex_update(s, s->tex, &r, s->menu_px, w * 4);
    } else if (work) {
#ifdef __SWITCH__
        if (gpu_up && (w <= 0 || h <= 0 || !gpu_ready(s, method, w, h))) {
            gpu_up = 0;
            if (!big_ready(s, f)) { method = MDRT_UPSCALE_OFF; f = 1; }
        }
#endif
        if (fresh) {
            const uint32_t *px = s->frame;
            if (blend) { mdrt_look_blend(blend, s->frame, w, h, w, s->blended, w); px = s->blended; }
            if (method) {                                 /* the game's frame, magnified */
#ifdef __SWITCH__
                if (gpu_up) {
                    SDL_Rect r = { 0, 0, w, h };
                    tex_update(s, s->tex, &r, px, w * 4);
                    if (!swgl_upscale_render(s->ren, gpu_m, s->tex, s->gpu_tex, s->gpu_mid, w, h)) {
                        gpu_up = 0;                           /* (shader or target failed: CPU this frame) */
                        if (!big_ready(s, f)) { method = MDRT_UPSCALE_OFF; f = 1; }
                    }
                }
#endif
                if (method && !gpu_up) {
                    SDL_Rect r = { 0, 0, w * f, h * f };
                    mdrt_upscale(method, px, w, h, w, s->big, w * f, s->big_scratch);
                    tex_update(s, s->big_tex, &r, s->big, w * f * 4);
                }
            } else {
                SDL_Rect r = { 0, 0, w, h };
                tex_update(s, s->tex, &r, px, w * 4);
            }
        }
        if (method) {
#ifdef __SWITCH__
            if (gpu_up) tex = s->gpu_tex;
            else tex = s->big_tex;
#else
            tex = s->big_tex;
#endif
            w *= f; h *= f;
        }
    }
    uint64_t perf_up = s->plog ? SDL_GetPerformanceCounter() : 0;
    s->redraw = 0;
    int ww, wh;
    ren_output_size(s, &ww, &wh);
#ifdef __SWITCH__
    int aspect = cols > 320 ? MDRT_ASPECT_SQUARE : s->aspect;   /* (4:3 would squeeze a wide picture) */
#else
    int aspect = s->aspect;
#endif
    mdrt_view v = mdrt_view_place(ww, wh, w, h, s->scale, aspect);
    SDL_Rect src = { 0, 0, w, h }, dst = { v.x, v.y, v.w, v.h }, *from = &src;
#ifdef __SWITCH__
    sdl_tex *scr = s->targets && ww > 0 && wh > 0 ? tex_cache_ready(s, s->screen_cache, 1, ww, wh, 1, 0) : NULL;
#else
    sdl_tex *scr = NULL;
#endif
    if (scr) ren_target(s, scr);
    ren_clear(s);
    uint64_t perf_c1 = s->plog ? SDL_GetPerformanceCounter() : 0;
    tex_blend(tex, SDL_BLENDMODE_NONE);
    tex_filter(tex, s->scale == MDRT_SCALE_SHARP ? 1 : 0);
    if (s->scale == MDRT_SCALE_SHARP && v.prescale > 1 && s->targets) {
        int pw = w * v.prescale, ph = h * v.prescale;     /* enlarged by a whole multiple first, then smoothly */
        sdl_tex *pre = tex_cache_ready(s, s->pre_cache, TEX_CACHE_SLOTS, pw, ph, 1, 1);
        if (pre) {
            tex_filter(tex, 0);
            ren_target(s, pre);
            ren_copy(s, tex, &src, NULL);
            ren_target(s, scr);
            tex = pre;
            from = NULL;
            tex_blend(tex, SDL_BLENDMODE_NONE);
        }
    }
    uint64_t perf_c2 = s->plog ? SDL_GetPerformanceCounter() : 0;
    ren_copy(s, tex, from, &dst);
    uint64_t perf_c3 = s->plog ? SDL_GetPerformanceCounter() : 0;
    int lift = tube ? mdrt_look_lift(s->scanlines, s->mask) : 0;
    sdl_tex *tube_tex = tube ? tube_ready(s, v.w, v.h, cols, lines) : NULL;
    if (tube_tex) {
        ren_copy(s, tube_tex, NULL, &dst);
        if (lift) {                                       /* (the light they took, given back) */
            tex_blend(tex, SDL_BLENDMODE_ADD);
            tex_mod(tex, lift, lift, lift);
            ren_copy(s, tex, from, &dst);
            tex_mod(tex, 255, 255, 255);
        }
    }
    uint64_t perf_c4 = s->plog ? SDL_GetPerformanceCounter() : 0;
    if (s->show_fps && game) fps_draw(s, &dst, cols, lines);
    uint64_t perf_c5 = s->plog ? SDL_GetPerformanceCounter() : 0;
    if (game || s->say_until) say_draw(s, &dst, cols, lines);
    uint64_t perf_prep = s->plog ? SDL_GetPerformanceCounter() : 0;
    if (s->plog) {
        perf_log *p = s->plog;
        p->win_c_clr_us = perf_us(p, perf_up, perf_c1);
        p->win_c_pre_us = perf_us(p, perf_c1, perf_c2);
        p->win_c_copy_us = perf_us(p, perf_c2, perf_c3);
        p->win_c_tube_us = perf_us(p, perf_c3, perf_c4);
        p->win_c_fps_us = perf_us(p, perf_c4, perf_c5);
        p->win_c_say_us = perf_us(p, perf_c5, perf_prep);
    }
    if (scr) {                                            /* (one blit of the finished frame to the screen) */
        ren_target(s, NULL);
        tex_blend(scr, SDL_BLENDMODE_NONE);
        tex_filter(scr, 0);
        SDL_Rect full = { 0, 0, ww, wh };
        ren_copy(s, scr, &full, &full);
    }
    ren_present(s);
    uint64_t perf_swap = s->plog ? SDL_GetPerformanceCounter() : 0;
#ifdef __SWITCH__
    if (fresh && draw_seq > 0) {                          /* (the game thread waits for this frame) */
        SDL_LockMutex(s->present_lock);
        SDL_AtomicSet(&s->present_done, draw_seq);
        SDL_CondSignal(s->present_cond);
        SDL_UnlockMutex(s->present_lock);
    }
#endif
    s->last_draw_ms = SDL_GetTicks();
    SDL_AtomicAdd(&s->frames_made, 1);                   /* (frames actually drawn, a second) */
#ifdef __SWITCH__
    gunstars_saltynx_frame((uint32_t)ww, (uint32_t)wh); /* (FPS and resolution for SaltyNX overlays) */
#endif
    if (s->plog && fresh && game) {
        perf_log *p = s->plog;
        uint64_t perf_end = SDL_GetPerformanceCounter();
        uint32_t wake = p->have_handoff ? perf_us(p, p->handoff_ts, perf_t0) : 0;
        perf_record_window_frame(s, perf_t0, perf_prep, perf_swap, perf_end, cols, lines, ww, wh,
                                 wake, perf_us(p, perf_t0, perf_lock), perf_us(p, perf_lock, perf_up),
                                 perf_us(p, perf_up, perf_prep));
        p->win_draw_end = perf_end;
    }
}

static void window_event(sdl *s, const SDL_WindowEvent *e)
{
#ifndef __SWITCH__
    int full = is_fullscreen(s);
#endif
    switch (e->event) {
    case SDL_WINDOWEVENT_FOCUS_LOST:                      /* (the game goes on: Esc pauses it) */
        memset(s->down, 0, sizeof s->down);               /* (no key stays held) */
        break;
    case SDL_WINDOWEVENT_SIZE_CHANGED:
#ifndef __SWITCH__
        if (!full) {
            mdrt_settings_set_int(s->set, "window.width", e->data1);
            mdrt_settings_set_int(s->set, "window.height", e->data2);
        }
#else
        s->warm = 1;
#endif
        s->redraw = 1;
        break;
    case SDL_WINDOWEVENT_MOVED:
#ifndef __SWITCH__
        if (!full) {
            mdrt_settings_set_int(s->set, "window.x", e->data1);
            mdrt_settings_set_int(s->set, "window.y", e->data2);
        }
#endif
        break;
    case SDL_WINDOWEVENT_EXPOSED: s->redraw = 1; break;
    default: break;
    }
}

/* a window's corner kept from last time, if a display still shows it */
#ifndef __SWITCH__
static int on_screen(int x, int y)
{
    for (int i = 0; i < SDL_GetNumVideoDisplays(); i++) {
        SDL_Rect r;
        if (!SDL_GetDisplayBounds(i, &r) && x + 40 >= r.x && x + 40 < r.x + r.w && y + 20 >= r.y && y + 20 < r.y + r.h) return 1;
    }
    return 0;
}
#endif

#ifndef __SWITCH__
static SDL_AudioDeviceID open_sound(sdl *s, SDL_AudioSpec *want)
{
    const char *device = mdrt_settings_get(s->set, "audio.device");
    SDL_AudioSpec got;
    if (device && *device) {
        SDL_AudioDeviceID d = SDL_OpenAudioDevice(device, 0, want, &got, 0);
        if (d) return d;
        fprintf(stderr, "no sound device \"%s\" (%s); the devices are:\n", device, SDL_GetError());
        for (int i = 0; i < SDL_GetNumAudioDevices(0); i++) fprintf(stderr, "  %s\n", SDL_GetAudioDeviceName(i, 0));
    }
    return SDL_OpenAudioDevice(NULL, 0, want, &got, 0);
}
#endif

/* netplay's connecting, before the game starts: a page of its own (Esc gives up); 1 when connected */
static void net_page(sdl *s, const char *const *lines, int n)
{
    SDL_LockMutex(s->lock);
    for (int i = 0; i < 320 * 224; i++) s->picture[i] = 0xFF101828u;   /* (320 wide, pitch 320) */
    for (int i = 0; i < n; i++) mdrt_menu_text(s->picture, 320, 224, 320, 16, 80 + 14 * i, lines[i], i ? 0xFFB0B8C8u : 0xFFFFFFFFu);
    s->width = 320;
    s->height = 224;
    s->fresh = 1;
    SDL_UnlockMutex(s->lock);
    draw(s);
}

/* the pads a peer plays, for the player: "pad 2", "pads 1 and 2", "pads 2, 3 and 4" */
static void pads_text(uint8_t pads, char *buf, size_t size)
{
    int n = 0, k = 0;
    for (int p = 0; p < MDRT_PADS; p++) n += pads >> p & 1;
    size_t at = (size_t)snprintf(buf, size, n == 1 ? "pad" : "pads");
    for (int p = 0; p < MDRT_PADS && at < size; p++)
        if (pads >> p & 1) at += (size_t)snprintf(buf + at, size - at, "%s%d", !k++ ? " " : k == n ? " and " : ", ", p + 1);
}

static int connect_session(sdl *s)
{
    mdrt_net *n = s->net;
    char where[160], peer[96], why[256];
    unsigned said = 0;                                    /* (a host's guests said to have joined, by place) */
    int answered = 0;                                     /* (a guest: the host's answer said) */
    if (s->net_udp) snprintf(where, sizeof where, mdrt_net_is_host(n) ? "Hosting on port %u" : "On port %u, reaching %s",
                             (unsigned)mdrt_udp_port(s->net_udp), mdrt_udp_peer(s->net_udp, peer, sizeof peer));
    else snprintf(where, sizeof where, "Connecting");
    notice(s, "netplay: waiting for the other players");
    for (uint32_t t0 = SDL_GetTicks();;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) return -1;
            if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) return 0;
            if (e.type == SDL_WINDOWEVENT || e.type == SDL_RENDER_TARGETS_RESET) s->redraw = 1;
        }
        int r = mdrt_net_connect(n);
        for (int k = 1; k < MDRT_PADS && mdrt_net_is_host(n); k++) {   /* (a host: each guest as it comes, and goes) */
            const char *name = mdrt_net_name_of(n, k);
            int here = mdrt_net_players_of(n, k) > 0;
            if (here && !(said >> k & 1)) {
                say(s, 5000, "%s has joined", name[0] ? name : "A player");
                printf("netplay: %s has joined\n", name[0] ? name : "a player");
                fflush(stdout);
                said |= 1u << k;
            } else if (!here) said &= ~(1u << k);
        }
        if (r == MDRT_NET_READY) {
            char mine[32], others[160] = "";
            if (s->net_udp) mdrt_udp_lock(s->net_udp);
            pads_text(mdrt_net_pads(n), mine, sizeof mine);
            int peers = mdrt_net_peers(n);
            for (int k = 0, j = 0; k < peers; k++) {
                if (k == mdrt_net_me(n)) continue;
                const char *name = mdrt_net_name_of(n, k);
                size_t at = strlen(others);
                snprintf(others + at, sizeof others - at, "%s%s", j ? (j == peers - 2 ? " and " : ", ") : "", name[0] ? name : "a player");
                j++;
            }
            snprintf(why, sizeof why, "netplay: playing with %.100s (%.48s), you play %.24s", others,
                     s->net_udp && !mdrt_net_is_host(n) ? mdrt_udp_peer(s->net_udp, peer, sizeof peer) : mdrt_net_is_host(n) ? "hosting" : "joined", mine);
            notice(s, why);
            if (!mdrt_net_is_host(n)) {                   /* (a guest: who is playing, the host first) */
                say(s, 5000, "Playing with %s", others);
                printf("netplay: playing with %s\n", others);
                fflush(stdout);
            }
            return 1;
        }
        if (r != MDRT_NET_CONNECTING) {                   /* (refused: said until a key or the window closes) */
            snprintf(why, sizeof why, "%s", mdrt_net_why(n));
            const char *lines[] = { "Netplay: no game", why, "", "Esc or close the window" };
            net_page(s, lines, 4);
            fprintf(stderr, "netplay: %s\n", why);
            snprintf(s->net_line, sizeof s->net_line, "netplay: %.180s", why);
            for (;;) {
                if (SDL_WaitEvent(&e) && e.type == SDL_QUIT) return -1;
                if (e.type == SDL_KEYDOWN) return 0;
                if (e.type == SDL_WINDOWEVENT) { s->redraw = 1; net_page(s, lines, 4); }
            }
        }
        char since[64], title[64], joined[200] = "", hint[2][64] = { "", "" };
        unsigned secs = (SDL_GetTicks() - t0) / 1000;
        snprintf(since, sizeof since, "Waiting %u s", secs);
        mdrt_net_room room;
        mdrt_net_room_get(n, &room);
        if (!mdrt_net_is_host(n) && room.answered && !answered) {   /* (a guest: in the host's waiting room) */
            const char *host = mdrt_net_peer_name(n);
            answered = 1;
            say(s, 5000, "Connected to %s", host[0] ? host : "the host");
            printf("netplay: connected to %s\n", host[0] ? host : "the host");
            fflush(stdout);
            notice(s, "netplay: connected, waiting for the other players");
        }
        if (mdrt_net_is_host(n)) {                        /* (a host: who is in so far) */
            int players = 0, total = s->net_all;
            for (int k = 0; k < MDRT_PADS; k++) players += mdrt_net_players_of(n, k);
            if (game_pads(s) <= 2) total = 2;
            snprintf(title, sizeof title, "Netplay: %d of %d players in", players, total);
            for (int k = 1; k < MDRT_PADS; k++) {
                if (!mdrt_net_players_of(n, k)) continue;
                const char *name = mdrt_net_name_of(n, k);
                size_t at = strlen(joined);
                snprintf(joined + at, sizeof joined - at, "%s%s (%d)", at ? ", " : "Joined: ", name[0] ? name : "a player", mdrt_net_players_of(n, k));
            }
        } else if (!room.answered) {                      /* (a guest the host has not answered: why not, if the system says) */
            const char *err = s->net_udp ? mdrt_udp_error(s->net_udp) : "";
            snprintf(title, sizeof title, "Netplay: reaching the host");
            snprintf(since, sizeof since, "No answer yet (%u s)", secs);
            if (err[0]) snprintf(joined, sizeof joined, "Cannot send: %.34s", err);
            if (secs >= 4) snprintf(hint[0], sizeof hint[0], "Are the host's address and port right?");
#ifdef __APPLE__
            if (secs >= 4 || err[0]) snprintf(hint[1], sizeof hint[1], "Mac: Privacy & Security > Local Network: allow");
#endif
        } else {                                          /* (a guest in the host's waiting room) */
            const char *host = mdrt_net_peer_name(n);
            snprintf(title, sizeof title, "Netplay: connected to %.24s", host[0] ? host : "the host");
            if (room.settings_have < room.settings_size)
                snprintf(since, sizeof since, "The host's settings: %u%%", (unsigned)(room.settings_have * 100 / room.settings_size));
            else if (room.players_total)
                snprintf(since, sizeof since, "Waiting for the others: %d of %d in", room.players, room.players_total);
            else snprintf(since, sizeof since, "Waiting for the others");
        }
        const char *refused = mdrt_net_why(n);
        const char *lines[] = { title, where, since, joined, refused[0] ? refused : hint[0], hint[1], "Esc gives up" };
        net_page(s, lines, 7);
        if (s->net_udp) mdrt_udp_wait(s->net_udp, 15);
        else SDL_Delay(15);
    }
}

/* the menu's session, once its game has stopped: freed */
static void net_free_owned(sdl *s)
{
    if (!s->net_owned) return;
    if (mdrt_net_state(s->net) == MDRT_NET_GO) mdrt_net_quit(s->net);   /* (still playing: goodbye) */
    mdrt_net_free(s->net);
    mdrt_udp_close(s->net_udp);
    s->net = NULL;
    s->net_udp = NULL;
    s->net_owned = 0;
}

/* the Online page's Start: a socket and a session as it says, the game stopped, connected, then a new
 * power on in the session (or, given up or refused, alone again with the page saying why) */
static void net_begin(sdl *s)
{
    char err[200], addr[128];
    if (s->net_role != NET_HOST && !s->net_addr[0]) { snprintf(s->menu.message, sizeof s->menu.message, "Type their address first"); return; }
    if (s->thread && !confirmed(s, I_NET_START, "stop this game")) return;
    if (s->net_role != NET_HOST) {                        /* (the port the page says, unless the address has one) */
        const char *colon = strrchr(s->net_addr, ':');
        int has_port = colon && (s->net_addr[0] == '[' ? colon > strchr(s->net_addr, ']') : strchr(s->net_addr, ':') == colon);
        if (has_port) snprintf(addr, sizeof addr, "%s", s->net_addr);
        else snprintf(addr, sizeof addr, strchr(s->net_addr, ':') ? "[%s]:%d" : "%s:%d", s->net_addr, s->net_port);
    }
    int playing = s->thread != NULL;
    if (s->net_owned) {                                   /* (the last session's socket has the port still: closed first, once its game stops) */
        if (!stop_game(s)) { snprintf(s->menu.message, sizeof s->menu.message, "The game would not stop"); return; }
        net_free_owned(s);
    }
    mdrt_udp *u = mdrt_udp_open(s->net_role == NET_JOIN ? 0 : (uint16_t)s->net_port, s->net_role == NET_HOST ? NULL : addr, err, sizeof err);
    if (!u) {
        if (playing && !s->thread) start_game(s);         /* (stopped for it: alone again, from power on) */
        snprintf(s->menu.message, sizeof s->menu.message, "%.120s", err);
        return;
    }
    int most = game_pads(s), here = most > 2 ? clamp(s->net_here, 1, most - 1) : 1;   /* (the client's game takes more than two: the page's) */
    mdrt_net_config c = { .role = s->net_role == NET_HOST ? MDRT_NET_HOST : s->net_role == NET_JOIN ? MDRT_NET_JOIN : MDRT_NET_EITHER,
                          .identity = s->o->net_identity, .name = s->net_name, .local_input = net_input, .input_user = s, .delay = s->net_delay,
                          .window = 8, .rollback = 30, .check_every = 60,
                          .players = here, .players_total = most > 2 ? clamp(s->net_all, here + 1, most) : 2 };
    c.link = mdrt_udp_link(u);
    if (!stop_game(s)) { mdrt_udp_close(u); snprintf(s->menu.message, sizeof s->menu.message, "The game would not stop"); return; }
    if (s->o->net_settings) {                             /* (this player's, sent if it hosts: from the menu's values, its save RAM written back) */
        if (s->o->options_use && s->opt_values) s->o->options_use(s->opt_values, s->user);
        c.settings = s->o->net_settings(&c.settings_size, s->user);
        if (!c.settings) c.settings_size = 0;
    }
    mdrt_net *n = mdrt_net_new(&c);
    if (!n) {                                             /* (alone again, from power on) */
        mdrt_udp_close(u);
        if (playing) start_game(s);
        snprintf(s->menu.message, sizeof s->menu.message, c.settings_size > MDRT_NET_MAX_SETTINGS ? "The game's settings are too big to send" : "Netplay could not start");
        return;
    }
    net_free_owned(s);
    s->net = n;
    s->net_udp = u;
    s->net_owned = 1;
    SDL_AtomicSet(&s->net_over, 0);
    s->net_line[0] = 0;
    close_menu(s);
    int r = connect_session(s);
    if (r < 0) { SDL_AtomicSet(&s->quit, 1); return; }
    if (r > 0) SDL_AtomicSet(&s->session, 1);
    if (!start_game(s)) { open_menu(s, PAGE_MAIN, I_ROM); snprintf(s->menu.message, sizeof s->menu.message, "The game could not start"); return; }
    if (!r) {                                             /* (alone again: the page says why) */
        if (!s->net_line[0]) snprintf(s->net_line, sizeof s->net_line, "netplay: given up");
        net_free_owned(s);
        open_menu(s, PAGE_NET, I_NET_START);
    }
}

#ifdef __SWITCH__
/* SDL's own dock handling follows the real console mode. ReverseNX-RT can choose a
 * fake mode while the game runs, so check the mode it gives every 100 ms and resize
 * the window to match: 1280x720 handheld, 1920x1080 docked. */
static void switch_mode_poll(sdl *s)
{
    static Uint32 next;
    static int last_real = -1, last_docked = -1, last_tw = -1, last_th = -1, last_w = -1, last_h = -1;
    static int last_pm = -1;
    static s32 last_dw = -1, last_dh = -1;
    if (!s->win) return;
    Uint32 now = SDL_GetTicks();
    if ((Sint32)(next - now) > 0) return;
    next = now + 500;
    /* ask for the 460.8 MHz handheld GPU profile (384 MHz if refused); docking keeps its own */
    gunstars_clock_set(1);
    int op_docked = appletGetOperationMode() == AppletOperationMode_Console;
    s32 dw = 0, dh = 0;
    Result drc = appletGetDefaultDisplayResolution(&dw, &dh);
    int have_disp = R_SUCCEEDED(drc) && dw > 0 && dh > 0;
    /* (applet and display can report docked on a handheld console: use the APM performance mode) */
    ApmPerformanceMode pm = ApmPerformanceMode_Normal;
    Result prc = apmGetPerformanceMode(&pm);
    if (R_FAILED(prc)) {
        pm = appletGetPerformanceMode();
        prc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    int real = R_SUCCEEDED(prc) ? (pm == ApmPerformanceMode_Boost) : (have_disp ? (dw > 1280 || dh > 720) : op_docked);
    int docked = gunstars_saltynx_docked(real);
    int tw = docked ? 1920 : 1280, th = docked ? 1080 : 720;
    int w = 0, h = 0;
    SDL_GetWindowSize(s->win, &w, &h);
    if (w != tw || h != th) {
        SDL_SetWindowSize(s->win, tw, th);
        set_vsync(s);                                    /* (the swap's surface is new: set the interval again) */
        s->warm = 1;
        s->redraw = 1;
        SDL_GetWindowSize(s->win, &w, &h);
    }
    if (real != last_real || docked != last_docked || tw != last_tw || th != last_th || w != last_w || h != last_h
        || dw != last_dw || dh != last_dh || (int)pm != last_pm) {
        fprintf(stderr, "[switch] mode: applet %s, display %ldx%ld (rc 0x%x), apm %d (rc 0x%x), real %s, game %s, target %dx%d, window %dx%d\n",
                op_docked ? "docked" : "handheld", (long)dw, (long)dh, (unsigned)drc,
                (int)pm, (unsigned)prc, real ? "docked" : "handheld", docked ? "docked" : "handheld", tw, th, w, h);
        last_real = real; last_docked = docked; last_tw = tw; last_th = th; last_w = w; last_h = h;
        last_dw = dw; last_dh = dh; last_pm = (int)pm;
    }
}
#endif

const char *mdrt_sdl_home(const char *app)
{
#ifdef __SWITCH__
    static char home[256];
    snprintf(home, sizeof home, "sdmc:/switch/%s", app && *app ? app : "pulseman");
    make_dir("sdmc:/switch");
    make_dir(home);
    return chdir(home) == 0 ? home : NULL;
#elif defined(__APPLE__)
    static char home[1024];
    char cwd[4];
    if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) return NULL;   /* (run from a shell: its directory, as elsewhere) */
    char *base = SDL_GetBasePath();                       /* (a bundle's: APP.app/Contents/Resources/) */
    int bundle = base && strstr(base, ".app/Contents/");
    SDL_free(base);
    if (!bundle) return NULL;
    char *pref = SDL_GetPrefPath("", app && *app ? app : "pulseman");   /* (~/Library/Application Support/APP/, made) */
    if (!pref) return NULL;
    snprintf(home, sizeof home, "%s", pref);
    SDL_free(pref);
    return chdir(home) == 0 ? home : NULL;
#else
    (void)app;
    return NULL;
#endif
}

int mdrt_sdl_run(mdrt_config *cfg, const mdrt_sdl_options *o, mdrt_game_fn game, void *user)
{
    sdl *s = calloc(1, sizeof *s);
    if (!s) return 1;
    colour_tables_init();
    s->o = o; s->cfg = cfg; s->game = game; s->user = user;
    s->binding = -1;
    s->capture = CTRL_NONE;
    s->text_editing = -1;
#ifdef __SWITCH__
    switch_pin_current(0);                               /* (render and event loop on core 0) */
    SDL_SetHint(SDL_HINT_THREAD_STACK_SIZE, "1048576");   /* (the game thread and capture thread get 1 MB) */
#endif
#ifdef __SWITCH__
    /* (our own audio driver: no SDL audio subsystem to initialize or close) */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
#else
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
#endif
    settings_load(s);
#ifdef __SWITCH__
    gunstars_saltynx_init();
#endif
    for (s->ncores = 0; s->ncores < 8 && mdrt_fm_cores(s->ncores); s->ncores++) s->core_label[s->ncores] = core_label(mdrt_fm_cores(s->ncores));
    fm_from_settings(s);
    if (!cfg->fm_core) cfg->fm_core = mdrt_fm_core();
#ifdef __SWITCH__
    int w = 1280, h = 720;
    if (gunstars_saltynx_docked(appletGetOperationMode() == AppletOperationMode_Console)) { w = 1920; h = 1080; }
    int x = SDL_WINDOWPOS_CENTERED, y = SDL_WINDOWPOS_CENTERED;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_OPENGL;
#else
    int w = mdrt_settings_get_int(s->set, "window.width", 960), h = mdrt_settings_get_int(s->set, "window.height", 672);
    if (o->scale > 0) { w = (s->aspect ? 299 : 320) * o->scale; h = 224 * o->scale; }
    if (w < 160 || h < 112) { w = 960; h = 672; }
    int x = SDL_WINDOWPOS_CENTERED, y = SDL_WINDOWPOS_CENTERED;
    if (mdrt_settings_get(s->set, "window.x") && mdrt_settings_get(s->set, "window.y")) {
        int kx = mdrt_settings_get_int(s->set, "window.x", 0), ky = mdrt_settings_get_int(s->set, "window.y", 0);
        if (on_screen(kx, ky)) { x = kx; y = ky; }
    }
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (mdrt_settings_get_int(s->set, "window.fullscreen", 0)) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
#endif
    s->win = SDL_CreateWindow(o->title ? o->title : "pulseman", x, y, w, h, flags);
#ifdef __SWITCH__
    if (s->win) {
        swgl_renderer *swren = NULL;
        if (swgl_init(&swren, s->win) == 0) s->ren = swren;
    }
    if (!s->ren) { fprintf(stderr, "switch: GLES renderer init failed: %s\n", SDL_GetError()); SDL_Quit(); return 1; }
    s->targets = 1;
#else
    Uint32 vs = s->vsync ? SDL_RENDERER_PRESENTVSYNC : 0;
    s->ren = s->win ? SDL_CreateRenderer(s->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE | vs) : NULL;
    if (s->win && !s->ren) s->ren = SDL_CreateRenderer(s->win, -1, SDL_RENDERER_ACCELERATED | vs);
    if (s->win && !s->ren) s->ren = SDL_CreateRenderer(s->win, -1, SDL_RENDERER_SOFTWARE);   /* no GPU */
    s->targets = SDL_RenderTargetSupported(s->ren);
#endif
    set_vsync(s);
    s->frame_event = SDL_RegisterEvents(1);
    s->tex = s->ren ? tex_create(s, PIC_W, PIC_H, 0, SDL_BLENDMODE_NONE, 0) : NULL;
    if (!s->tex) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); SDL_Quit(); return 1; }
#ifdef __SWITCH__
    s->rate = cfg->audio_rate ? cfg->audio_rate : SW_AUDIO_RATE;
    cfg->audio_rate = s->rate;
    s->sw_audio_lock = SDL_CreateMutex();
    s->sw_audio_ring = malloc(SW_AUDIO_RING * 2 * sizeof *s->sw_audio_ring);
    s->sw_audio_prefill = (Uint32)clamp(s->queue_frames * 400, 800, 4000);
    if (s->sw_audio_lock && s->sw_audio_ring) s->sw_audio_thread = SDL_CreateThread(sw_audio_thread, "sound", s);
    if (!s->sw_audio_thread) fprintf(stderr, "no sound thread (%s): the frames keep time by the clock\n", SDL_GetError());
#else
    SDL_AudioSpec want = { 0 };
    want.freq = cfg->audio_rate ? (int)cfg->audio_rate : 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;
    s->dev = open_sound(s, &want);
    if (!s->dev) fprintf(stderr, "no sound (%s): the frames keep time by the clock\n", SDL_GetError());
    s->rate = (uint32_t)want.freq;
    cfg->audio_rate = s->rate;
#endif
    for (int i = 0; i < SDL_NumJoysticks(); i++) ctrl_added(s, i);
    s->lock = SDL_CreateMutex();
#ifdef __SWITCH__
    s->present_lock = SDL_CreateMutex();
    s->present_cond = SDL_CreateCond();
    s->warm = 1;
#endif
    s->cap_lock = SDL_CreateMutex();
    s->save_lock = SDL_CreateMutex();
    s->cap = mdrt_capture_new(0);
    if (!s->cap) s->replay = 0;
    else capture_set(s);
    perf_init(s);
    cfg->platform = (mdrt_platform){ .user = s, .present = present, .audio = audio, .wait = frame_wait, .input = input, .requests = requests,
                                     .request_path = request_path, .idle = idle };
    mdrt_menu_init(&s->menu);
    char why[1200] = "";
    if (o->rom_check && !first_rom(s, why, sizeof why)) {   /* no ROM yet: the menu's ROM page */
        act(s, I_ROM);
        s->menu_open = 1;
        SDL_AtomicSet(&s->in_menu, 1);
        put_text(s->menu.message, sizeof s->menu.message, why[0] ? why : o->rom_hint ? o->rom_hint : "", 0);
    } else if (o->net && (s->net = o->net, s->net_udp = o->net_udp, connect_session(s) <= 0)) SDL_AtomicSet(&s->quit, 1);   /* (netplay: given up, or refused) */
    else {
        if (o->net) SDL_AtomicSet(&s->session, 1);
        if (!start_game(s)) { fprintf(stderr, "the game could not start (no FM core %s in this build?)\n", cfg->fm_core); SDL_Quit(); return 1; }
    }
    while (!SDL_AtomicGet(&s->quit)) {
        SDL_Event e;
        if (s->plog && s->plog->win_draw_end)
            s->plog->win_post_us = perf_us(s->plog, s->plog->win_draw_end, SDL_GetPerformanceCounter());
        int got_event = SDL_WaitEventTimeout(&e, 4);
        uint64_t perf_woke = s->plog ? SDL_GetPerformanceCounter() : 0;
        if (got_event) do {
            if (e.type == SDL_QUIT) request_quit(s);
            else if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                SDL_Scancode k = e.key.keysym.scancode;
                if (k > SDL_SCANCODE_UNKNOWN && k < SDL_NUM_SCANCODES && !s->menu_open) s->down[k] = e.type == SDL_KEYDOWN;
                if (e.type == SDL_KEYDOWN) key_pressed(s, k, (SDL_Keymod)e.key.keysym.mod, e.key.repeat);
            } else if (e.type == SDL_TEXTINPUT) {
                if (s->menu_open && s->menu.editing >= 0 && mdrt_menu_type(&s->menu, e.text.text)) s->redraw = 1;
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN) pad_pressed(s, (SDL_GameControllerButton)e.cbutton.button, e.cbutton.which);
            else if (e.type == SDL_CONTROLLERAXISMOTION) pad_axis(s, e.caxis.axis, e.caxis.value, e.caxis.which);
            else if (e.type == SDL_WINDOWEVENT) window_event(s, &e.window);
            else if (e.type == SDL_RENDER_TARGETS_RESET) s->redraw = 1;
            else if (e.type == s->frame_event) SDL_AtomicSet(&s->frame_posted, 0);   /* (drawn below) */
            else if (e.type == SDL_CONTROLLERDEVICEADDED || e.type == SDL_CONTROLLERDEVICEREMOVED) {
                if (e.type == SDL_CONTROLLERDEVICEADDED) ctrl_added(s, e.cdevice.which);
                else ctrl_removed(s, e.cdevice.which);
                if (s->menu_open && s->page == PAGE_PLAYERS && s->binding < 0) build_page(s, PAGE_PLAYERS, s->menu.items[s->menu.sel].id);
            }
        } while (SDL_PollEvent(&e));
        if (s->thread && SDL_AtomicGet(&s->done) && !SDL_AtomicGet(&s->stop)) break;   /* the game ended by itself */
#ifdef __SWITCH__
        switch_mode_poll(s);
#endif
        read_buttons(s);
        text_input_sync(s);
        if (s->plog) s->plog->win_pre_us = perf_us(s->plog, perf_woke, SDL_GetPerformanceCounter());
        int do_draw = 1;
        if (s->last_draw_ms && !s->menu_open) {
            uint32_t since = SDL_GetTicks() - s->last_draw_ms;
#ifdef __SWITCH__
            int locked = vsync_locked(s);
#else
            int locked = 1;
#endif
            if (s->fresh) {
                if (!locked && since < 17) do_draw = 0;   /* (fast/slow: one look a refresh, no queue) */
            } else if (s->redraw && since < 12) {
                do_draw = 0;                               /* (an extra draw waits for the next look) */
            }
        }
        if (do_draw) draw(s);
        if (s->perf_pending && (!s->thread || SDL_AtomicGet(&s->perf_parked) || SDL_AtomicGet(&s->done))) {
            s->perf_pending = 0;
            perf_flush(s, "menu");
        }
        check_pending(s);
        show_note(s);
        check_saves(s, 0);
        capture_status(s);
        if (s->quitting && s->pending < 0) quit(s);       /* (the Autosave saved, or not to be) */
        if (SDL_AtomicGet(&s->session) && SDL_AtomicGet(&s->net_over)) {   /* (netplay over: the game plays on alone) */
            SDL_AtomicSet(&s->session, 0);
            char line[200];
            SDL_LockMutex(s->lock);
            snprintf(line, sizeof line, "%s", s->net_line);
            SDL_UnlockMutex(s->lock);
            notice(s, line);
            s->notice_until = SDL_GetTicks() + 6000;
            const char *over = !strncmp(line, "netplay: ", 9) ? line + 9 : line;
            say(s, 6000, "%.60s", !strcmp(over, "this player left") ? "You left the session" : over);
        }
        if (SDL_AtomicGet(&s->session) && SDL_GetTicks() - s->net_shown >= 1000) { s->net_shown = SDL_GetTicks(); title_now(s); }
        if (s->notice_until) title_now(s);
        if (mdrt_settings_dirty(s->set) && SDL_GetTicks() - s->set_saved > 1000) settings_write(s);
    }
    settings_write(s);
    quit(s);
    int stopped = 1;
    if (s->thread) {                                      /* give the game a moment to stop */
        for (int i = 0; i < 200 && !SDL_AtomicGet(&s->done); i++) SDL_Delay(10);
        stopped = SDL_AtomicGet(&s->done);
#ifdef __SWITCH__
        /* (the homebrew loader reuses this process: no thread may outlive the NRO) */
        if (!stopped) {
            fprintf(stderr, "switch: game thread still stopping; waiting\n");
            for (int i = 0; i < 800 && !SDL_AtomicGet(&s->done); i++) SDL_Delay(10);
        }
        SDL_WaitThread(s->thread, NULL);
        stopped = 1;
#else
        if (stopped) SDL_WaitThread(s->thread, NULL);
        else SDL_DetachThread(s->thread);                 /* (it would not stop: the process ends it) */
#endif
    }
    if (s->rec) record(s);                                /* (a recording at quitting: saved) */
    if (saving_percent(s) >= 0) { printf("finishing the GIF...\n"); fflush(stdout); }
    check_saves(s, 1);
    perf_exit(s, stopped);
#ifdef __SWITCH__
    if (s->sw_audio_thread) { SDL_AtomicSet(&s->sw_audio_quit, 1); SDL_WaitThread(s->sw_audio_thread, NULL); s->sw_audio_thread = NULL; }
    if (s->sw_audio_lock) SDL_DestroyMutex(s->sw_audio_lock);
    free(s->sw_audio_ring);
    free(s->sw_resampled);
    if (s->text_editing >= 0) SDL_StopTextInput();
#else
    if (s->dev) SDL_CloseAudioDevice(s->dev);
#endif
    mdrt_settings_free(s->set);
    mdrt_menu_free(&s->menu);
    free_entries(s);
    free(s->frame); free(s->blended); free(s->big); free(s->big_scratch); free(s->pending_pic); free(s->opt_values);
    for (int i = 0; s->opt_custom && i < s->o->noptions; i++) free(s->opt_custom[i].labels);
    free(s->opt_custom);
    free(s->sess_values);
#ifdef __SWITCH__
    if (s->ren) {
        if (s->tex) tex_destroy(s, s->tex);
        if (s->big_tex) tex_destroy(s, s->big_tex);
        if (s->fps_tex) tex_destroy(s, s->fps_tex);
        for (int i = 0; i < TEX_CACHE_SLOTS; i++) {
            if (s->pre_cache[i].tex) tex_destroy(s, s->pre_cache[i].tex);
            if (i == 0 && s->screen_cache[0].tex) tex_destroy(s, s->screen_cache[0].tex);
            if (s->tube_cache[i].tex) tex_destroy(s, s->tube_cache[i].tex);
            if (s->gpu_cache[i].tex) tex_destroy(s, s->gpu_cache[i].tex);
            if (s->gpu_mid_cache[i].tex) tex_destroy(s, s->gpu_mid_cache[i].tex);
        }
    }
    swgl_renderer *swren = s->ren;
    SDL_Window *swin = s->win;
#endif
    if (stopped) {                                        /* (else the thread still has them) */
        mdrt_free(s->m);
        mdrt_capture_free(s->cap);
        SDL_DestroyMutex(s->lock); SDL_DestroyMutex(s->cap_lock); SDL_DestroyMutex(s->save_lock);
#ifdef __SWITCH__
        if (s->present_lock) SDL_DestroyMutex(s->present_lock);
        if (s->present_cond) SDL_DestroyCond(s->present_cond);
#endif
        net_free_owned(s);
        free(s->loud); free(s->stretched); free(s->rom); free(s);
    }
#ifdef __SWITCH__
    mdrt_upscale_shutdown();
    gunstars_saltynx_shutdown();
    if (swren) swgl_shutdown(swren);
    gunstars_clock_shutdown();
    if (swin) SDL_DestroyWindow(swin);
#endif
    SDL_Quit();
    return 0;
}
