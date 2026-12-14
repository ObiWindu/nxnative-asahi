#include "platform/linux/nx_window.h"
#include "platform/linux/nx_platform.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "dm_input.h"   // host input seam (dm/host/dm_input.h)
#include "hle_haptics.h"   // dm_haptic_state (types only here; the functions are weak below so platform-only tests link)
// The unit tests link the platform layer without the HID/haptics service; the app has the strong definitions in hle_haptics.c.
#pragma weak dm_haptics_init
#pragma weak dm_haptics_route
#pragma weak dm_haptics_suspend
#include "ctrl_prompt.h" // the controller applet prompt state machine (dm/host)
// The unit tests link the platform layer without the HID service; the app has
// the strong definitions in hle_hid.c.
extern void dm_input_set(uint64_t, int32_t, int32_t, int32_t, int32_t) __attribute__((weak));
extern void dm_pad_set_player(int, uint64_t, int32_t, int32_t, int32_t, int32_t) __attribute__((weak));
extern void dm_pad_players(uint32_t) __attribute__((weak));
extern int dm_players_reported(void) __attribute__((weak));

// SDL3 ABI subset. The runtime library is a distribution package; the dev
// headers are not required. Keep this list in sync with the SDL3 API version
// the project documents. All types below are the ABI types SDL3 uses.
typedef struct SDL_Window SDL_Window;
typedef struct SDL_Gamepad SDL_Gamepad;
typedef uint32_t SDL_InitFlags;
typedef uint64_t SDL_WindowFlags;
typedef uint32_t SDL_JoystickID;

enum { SDL_INIT_VIDEO = 0x00000020u, SDL_INIT_JOYSTICK = 0x00000200u, SDL_INIT_GAMEPAD = 0x00002000u, SDL_INIT_AUDIO = 0x00000010u };
enum { SDL_WINDOW_VULKAN = 0x10000000ull, SDL_WINDOW_RESIZABLE = 0x00000020ull, SDL_WINDOW_FULLSCREEN = 0x00000001ull };
enum { SDL_EVENT_QUIT = 0x100, SDL_EVENT_WINDOW_CLOSE_REQUESTED = 0x210 };
enum { SDL_EVENT_WINDOW_FOCUS_GAINED = 0x20C, SDL_EVENT_WINDOW_FOCUS_LOST = 0x20D };
enum { SDL_EVENT_KEY_DOWN = 0x300, SDL_EVENT_TEXT_INPUT = 0x303 };
// SDL_KeyboardEvent fields used here, by byte offset (SDL3 ABI, stable):
// type@0, timestamp@8, windowID@16, which@20, scancode@24, key@28.
enum { EV_SCANCODE_OFF = 24, EV_TEXT_OFF = 24 };
// SDL scancodes (physical keys, stable): Return, Escape, Backspace.
enum { SC_RETURN = 40, SC_ESCAPE = 41, SC_BACKSPACE = 42, SC_LEFT = 80, SC_RIGHT = 79 };

typedef struct {
    void *pfn;
} NxSdlSym;

enum win_session { WIN_NONE, WIN_TEXT, WIN_CTRL, WIN_USER };

struct NxWindow {
    void *lib;
    SDL_Window *win;
    int vulkan;
    int should_close;
    char backend[32];
    char title[128];
    SDL_Gamepad *pads[8];
    SDL_JoystickID pad_ids[8];
    int npads;
    // Modal prompt session (text input or controller applet), fed by the
    // pump thread and waited on by the guest thread.
    enum win_session session;
    pthread_mutex_t session_mu;
    pthread_cond_t session_cv;
    int session_done;          // the waiting thread has its answer
    int session_result;        // text: 1 ok / 0 cancel; ctrl: q.ok once settled
    char *text_buf;
    size_t text_len, text_cap; // text_cap excludes the NUL
    ctrl_prompt ctrl;
    int ev_confirm, ev_cancel; // key edges seen since the last pump step
    int ev_left, ev_right;     // arrow-key edges for the user picker (event-driven, like Return/Escape above)
    uint64_t last_kb;          // button levels from the last poll_input
    uint64_t last_pad;         // first gamepad's buttons, same poll
    char ctrl_title[192];      // last prompt title set (avoid per-pump churn)
    const front_user *user_list;   // WIN_USER session state (owned by the waiting guest thread)
    int user_count, user_index, user_create, user_skip;
    uint64_t user_prev;
    int session_init;
};

static void *g_sdl;
static int g_sdl_refs;
static bool (*p_SDL_Init)(SDL_InitFlags);
static bool (*p_SDL_InitSubSystem)(SDL_InitFlags);
static void (*p_SDL_Quit)(void);
static const char *(*p_SDL_GetError)(void);
static SDL_Window *(*p_SDL_CreateWindow)(const char *, int, int, SDL_WindowFlags);
static void (*p_SDL_DestroyWindow)(SDL_Window *);
static bool (*p_SDL_PollEvent)(void *);
static bool (*p_SDL_WaitEventTimeout)(void *, int32_t);
static bool (*p_SDL_StartTextInput)(SDL_Window *);
static bool (*p_SDL_StopTextInput)(SDL_Window *);
static bool (*p_SDL_GetWindowSizeInPixels)(SDL_Window *, int *, int *);
static const char *(*p_SDL_GetCurrentVideoDriver)(void);
static const char *const *(*p_SDL_Vulkan_GetInstanceExtensions)(uint32_t *);
static bool (*p_SDL_Vulkan_CreateSurface)(SDL_Window *, VkInstance, const VkAllocationCallbacks *, VkSurfaceKHR *);
static bool (*p_SDL_SetWindowTitle)(SDL_Window *, const char *);
static bool (*p_SDL_SetWindowSize)(SDL_Window *, int, int);
static const uint8_t *(*p_SDL_GetKeyboardState)(int *);
static SDL_JoystickID *(*p_SDL_GetGamepads)(int *);
static void (*p_SDL_free)(void *);
static SDL_Gamepad *(*p_SDL_OpenGamepad)(SDL_JoystickID);
static void (*p_SDL_CloseGamepad)(SDL_Gamepad *);
static bool (*p_SDL_GetGamepadButton)(SDL_Gamepad *, int);
static int16_t (*p_SDL_GetGamepadAxis)(SDL_Gamepad *, int);
static const char *(*p_SDL_GetGamepadName)(SDL_Gamepad *);
static bool (*p_SDL_RumbleGamepad)(SDL_Gamepad *, uint16_t, uint16_t, uint32_t);   // optional: absent SDL3 builds without rumble
static bool (*p_SDL_SetHint)(const char *, const char *);                          // optional

#define LOAD(n) do { *(void **)(&p_##n) = dlsym(g_sdl, #n); if (!p_##n) { NX_LOGE("SDL3 is missing %s: %s", #n, dlerror()); return -1; } } while (0)

static int sdl_load(void) {
    if (g_sdl) return 0;
    g_sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) g_sdl = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) {
        NX_LOGE("SDL3 runtime not found (%s); install SDL3 (Fedora: sdl3)", dlerror());
        return -1;
    }
    LOAD(SDL_Init); LOAD(SDL_InitSubSystem); LOAD(SDL_Quit); LOAD(SDL_GetError);
    LOAD(SDL_CreateWindow); LOAD(SDL_DestroyWindow); LOAD(SDL_PollEvent);
    LOAD(SDL_WaitEventTimeout); LOAD(SDL_StartTextInput); LOAD(SDL_StopTextInput);
    LOAD(SDL_GetWindowSizeInPixels); LOAD(SDL_GetCurrentVideoDriver);
    LOAD(SDL_Vulkan_GetInstanceExtensions); LOAD(SDL_Vulkan_CreateSurface);
    LOAD(SDL_SetWindowTitle); LOAD(SDL_SetWindowSize);
    LOAD(SDL_GetKeyboardState); LOAD(SDL_GetGamepads); LOAD(SDL_free);
    LOAD(SDL_OpenGamepad); LOAD(SDL_CloseGamepad); LOAD(SDL_GetGamepadButton);
    LOAD(SDL_GetGamepadAxis); LOAD(SDL_GetGamepadName);
    *(void **)(&p_SDL_RumbleGamepad) = dlsym(g_sdl, "SDL_RumbleGamepad");   // soft: rumble is an enhancement, not a requirement
    *(void **)(&p_SDL_SetHint) = dlsym(g_sdl, "SDL_SetHint");
    return 0;
}

// ---------------------------------------------------------------- game vibration (rumble)
// hle_haptics.c holds the game's persistent motor state; this front end is its output sink (haptics_apple.m's
// apply on macOS). The sink runs under the haptics lock and only copies the snapshot; poll_input applies it to
// the SDL gamepad. DM_RUMBLE=0 disables (default on, as upstream); DM_RUMBLE_GAIN (0..16, default 1) scales
// amplitudes and DM_RUMBLE_MIN (0..0.9, default 0) silences and stretches the rest, both as in haptics_apple.m.
static pthread_mutex_t g_haptic_mu = PTHREAD_MUTEX_INITIALIZER;
static dm_haptic_state g_haptic_state;
static int g_haptic_have;
static float g_rumble_gain = 1.0f, g_rumble_min;
static int g_haptics_inited;
static void haptics_sink(dm_haptic_state s) {
    pthread_mutex_lock(&g_haptic_mu);
    g_haptic_state = s;
    g_haptic_have = 1;
    pthread_mutex_unlock(&g_haptic_mu);
}
static float rumble_controller_level(float x) {
    x = x > 0 && x < 1 ? x : (x >= 1 ? 1 : 0);
    return x <= g_rumble_min ? 0 : (x - g_rumble_min) / (1 - g_rumble_min);
}
static void haptics_apply(NxWindow *w) {
    if (!p_SDL_RumbleGamepad || !w->npads) return;
    dm_haptic_state s;
    pthread_mutex_lock(&g_haptic_mu);
    s = g_haptic_state;
    int have = g_haptic_have;
    pthread_mutex_unlock(&g_haptic_mu);
    if (!have || s.player != 0) return;
    float lo = rumble_controller_level(s.motor[0].amplitude_low * g_rumble_gain);
    float hi = rumble_controller_level(s.motor[1].amplitude_high * g_rumble_gain);
    // The two guest motors are the low/high bands of one SDL rumble pair; re-sent while the poll runs so the
    // persistent state holds between calls (100 ms covers the 16 ms cadence with slack).
    static uint32_t last_lo_hi;
    uint32_t pair = ((uint32_t)(lo * 65535.0f) << 16) | (uint32_t)(hi * 65535.0f);
    if (pair || pair != last_lo_hi) p_SDL_RumbleGamepad(w->pads[0], (uint16_t)(lo * 65535.0f), (uint16_t)(hi * 65535.0f), 100);
    last_lo_hi = pair;
}
static void haptics_init_once(void) {
    if (g_haptics_inited) return;
    g_haptics_inited = 1;
    const char *e = getenv("DM_RUMBLE_GAIN");
    if (e) { float v = strtof(e, NULL); if (v == v) g_rumble_gain = v < 0 ? 0 : v > 16 ? 16 : v; }
    e = getenv("DM_RUMBLE_MIN");
    if (e) { float v = strtof(e, NULL); if (v == v) g_rumble_min = v < 0 ? 0 : v > 0.9f ? 0.9f : v; }
    e = getenv("DM_RUMBLE");
    if (dm_haptics_init) dm_haptics_init(haptics_sink, !e || atoi(e) != 0);
}

NxWindow *nx_window_create(const char *title, int width, int height, int vulkan, int resizable) {
    if (sdl_load() != 0) return NULL;
    haptics_init_once();
    if (!g_sdl_refs) {
        if (!p_SDL_Init(SDL_INIT_VIDEO)) {
            NX_LOGE("SDL_Init(VIDEO) failed: %s", p_SDL_GetError());
            return NULL;
        }
        if (p_SDL_SetHint && !getenv("SDL_JOYSTICK_HIDAPI_SWITCH2"))
            p_SDL_SetHint("SDL_JOYSTICK_HIDAPI_SWITCH2", "1");
        if (!p_SDL_InitSubSystem(SDL_INIT_GAMEPAD))
            NX_LOGW("SDL gamepad subsystem unavailable: %s", p_SDL_GetError());
        g_sdl_refs = 1;
    }
    SDL_WindowFlags flags = (vulkan ? SDL_WINDOW_VULKAN : 0) | (resizable ? SDL_WINDOW_RESIZABLE : 0);
    { const char *fs = getenv("DM_FULLSCREEN"); if (fs && *fs && strcmp(fs, "0")) flags |= SDL_WINDOW_FULLSCREEN; }   // DM_FULLSCREEN=1 starts fullscreen (front_mac.m's knob; the desktop mode is the display's own)
    SDL_Window *win = p_SDL_CreateWindow(title, width, height, flags);
    if (!win) {
        NX_LOGE("SDL_CreateWindow(%dx%d) failed: %s", width, height, p_SDL_GetError());
        return NULL;
    }
    NxWindow *w = calloc(1, sizeof *w);
    if (!w) { p_SDL_DestroyWindow(win); return NULL; }
    w->lib = g_sdl;
    w->win = win;
    w->vulkan = vulkan;
    snprintf(w->title, sizeof w->title, "%s", title ? title : "nxnative");
    pthread_mutex_init(&w->session_mu, NULL);
    pthread_cond_init(&w->session_cv, NULL);
    w->session_init = 1;
    const char *drv = p_SDL_GetCurrentVideoDriver();
    snprintf(w->backend, sizeof w->backend, "%s", drv ? drv : "unknown");
    NX_LOGI("window: %dx%d, backend %s, Vulkan %s", width, height, w->backend, vulkan ? "yes" : "no");
    return w;
}

void nx_window_destroy(NxWindow *w) {
    if (!w) return;
    if (w->session_init) {
        pthread_mutex_lock(&w->session_mu);
        w->session_done = 1; w->session_result = 0; w->session = WIN_NONE;
        pthread_cond_broadcast(&w->session_cv);
        pthread_mutex_unlock(&w->session_mu);
        pthread_mutex_destroy(&w->session_mu);
        pthread_cond_destroy(&w->session_cv);
    }
    for (int i = 0; i < w->npads; i++) {
        if (w->pads[i]) {
            if (p_SDL_RumbleGamepad) p_SDL_RumbleGamepad(w->pads[i], 0, 0, 0);
            p_SDL_CloseGamepad(w->pads[i]);
            w->pads[i] = NULL;
        }
    }
    w->npads = 0;
    free(w->text_buf);
    if (w->win) p_SDL_DestroyWindow(w->win);
    free(w);
}

// SDL3 scancodes are stable across platforms. The mapping is documented in
// docs/TROUBLESHOOTING.md and can be changed without touching the HID service.
static uint64_t keyboard_buttons(const uint8_t *k) {
    uint64_t b = 0;
    if (!k) return 0;
    if (k[44] || k[29]) b |= DM_BTN_A;        // Space / Z
    if (k[27]) b |= DM_BTN_B;                 // X
    if (k[6]) b |= DM_BTN_X;                  // C
    if (k[25]) b |= DM_BTN_Y;                 // V
    if (k[20]) b |= DM_BTN_L;                 // Q
    if (k[8]) b |= DM_BTN_R;                  // E
    if (k[30]) b |= DM_BTN_ZL;                // 1
    if (k[31]) b |= DM_BTN_ZR;                // 2
    if (k[40]) b |= DM_BTN_PLUS;              // Return
    if (k[42]) b |= DM_BTN_MINUS;             // Backspace
    if (k[82]) b |= DM_BTN_UP;                // Up
    if (k[81]) b |= DM_BTN_DOWN;              // Down
    if (k[80]) b |= DM_BTN_LEFT;              // Left
    if (k[79]) b |= DM_BTN_RIGHT;             // Right
    // Left/Right stick clicks are F/G (mapped in poll_input); S and L are stick directions.
    return b;
}

static void poll_input(NxWindow *w) {
    const uint8_t *k = p_SDL_GetKeyboardState(NULL);
    uint64_t kb = keyboard_buttons(k);
    int lx = 0, ly = 0, rx = 0, ry = 0;
    if (k) {
        lx = (k[7] ? DM_STICK_MAX : 0) - (k[4] ? DM_STICK_MAX : 0);    // D / A
        ly = (k[26] ? DM_STICK_MAX : 0) - (k[22] ? DM_STICK_MAX : 0);  // W / S
        rx = (k[15] ? DM_STICK_MAX : 0) - (k[13] ? DM_STICK_MAX : 0);  // L / J
        ry = (k[12] ? DM_STICK_MAX : 0) - (k[14] ? DM_STICK_MAX : 0);  // I / K
        if (k[9]) kb |= DM_BTN_LS;    // F
        if (k[10]) kb |= DM_BTN_RS;   // G
    }
    w->last_kb = kb;
    w->last_pad = 0;
    if (dm_input_set && w->session == WIN_NONE) dm_input_set(kb, lx, ly, rx, ry);

    int n = 0;
    SDL_JoystickID *ids = p_SDL_GetGamepads(&n);
    // Reconcile connected gamepads against open slots so hotplugging, unplugging,
    // and multi-controller setups (including Switch 2 Pro) always stay in sync.
    for (int i = 0; i < w->npads; ) {
        int still_here = 0;
        for (int j = 0; j < n; j++) if (ids && ids[j] == w->pad_ids[i]) { still_here = 1; break; }
        if (!still_here) {
            if (p_SDL_RumbleGamepad && w->pads[i]) p_SDL_RumbleGamepad(w->pads[i], 0, 0, 0);
            if (w->pads[i]) p_SDL_CloseGamepad(w->pads[i]);
            if (i == 0 && dm_haptics_route) dm_haptics_route(0, 0);
            for (int k = i + 1; k < w->npads; k++) { w->pads[k - 1] = w->pads[k]; w->pad_ids[k - 1] = w->pad_ids[k]; }
            w->npads--;
            w->pads[w->npads] = NULL;
            w->pad_ids[w->npads] = 0;
            continue;
        }
        i++;
    }
    for (int j = 0; j < n && w->npads < 8; j++) {
        if (!ids) break;
        int already = 0;
        for (int i = 0; i < w->npads; i++) if (w->pad_ids[i] == ids[j]) { already = 1; break; }
        if (already) continue;
        SDL_Gamepad *g = p_SDL_OpenGamepad(ids[j]);
        if (g) {
            int slot = w->npads++;
            w->pads[slot] = g;
            w->pad_ids[slot] = ids[j];
            if (slot == 0 && dm_haptics_route) dm_haptics_route(0, 1);
            NX_LOGI("gamepad connected (slot %d): %s", slot, p_SDL_GetGamepadName(g));
        }
    }
    if (ids) p_SDL_free(ids);
    if (w->npads > 0) {
        uint32_t mask = 0;
        for (int p = 0; p < w->npads; p++) {
            SDL_Gamepad *g = w->pads[p];
            if (!g) continue;
            uint64_t b = 0;
            if (p_SDL_GetGamepadButton(g, 0)) b |= DM_BTN_B;
            if (p_SDL_GetGamepadButton(g, 1)) b |= DM_BTN_A;
            if (p_SDL_GetGamepadButton(g, 2)) b |= DM_BTN_Y;
            if (p_SDL_GetGamepadButton(g, 3)) b |= DM_BTN_X;
            if (p_SDL_GetGamepadButton(g, 4)) b |= DM_BTN_MINUS;
            if (p_SDL_GetGamepadButton(g, 6)) b |= DM_BTN_PLUS;
            if (p_SDL_GetGamepadButton(g, 7)) b |= DM_BTN_LS;
            if (p_SDL_GetGamepadButton(g, 8)) b |= DM_BTN_RS;
            if (p_SDL_GetGamepadButton(g, 9)) b |= DM_BTN_L;
            if (p_SDL_GetGamepadButton(g, 10)) b |= DM_BTN_R;
            if (p_SDL_GetGamepadButton(g, 11)) b |= DM_BTN_UP;
            if (p_SDL_GetGamepadButton(g, 12)) b |= DM_BTN_DOWN;
            if (p_SDL_GetGamepadButton(g, 13)) b |= DM_BTN_LEFT;
            if (p_SDL_GetGamepadButton(g, 14)) b |= DM_BTN_RIGHT;
            // Negate in int32_t and clamp to [-DM_STICK_MAX, DM_STICK_MAX]:
            // negating Sint16 -32768 produces +32768, which wraps to -32768
            // when packed into int16_t in hle_hid.c (full up -> full down).
            int32_t ax = (int32_t)p_SDL_GetGamepadAxis(g, 0);
            int32_t ay = -(int32_t)p_SDL_GetGamepadAxis(g, 1);
            int32_t bx = (int32_t)p_SDL_GetGamepadAxis(g, 2);
            int32_t by = -(int32_t)p_SDL_GetGamepadAxis(g, 3);
            if (ax > DM_STICK_MAX) ax = DM_STICK_MAX; else if (ax < -DM_STICK_MAX) ax = -DM_STICK_MAX;
            if (ay > DM_STICK_MAX) ay = DM_STICK_MAX; else if (ay < -DM_STICK_MAX) ay = -DM_STICK_MAX;
            if (bx > DM_STICK_MAX) bx = DM_STICK_MAX; else if (bx < -DM_STICK_MAX) bx = -DM_STICK_MAX;
            if (by > DM_STICK_MAX) by = DM_STICK_MAX; else if (by < -DM_STICK_MAX) by = -DM_STICK_MAX;
            if (p_SDL_GetGamepadAxis(g, 4) > 8000) b |= DM_BTN_ZL;
            if (p_SDL_GetGamepadAxis(g, 5) > 8000) b |= DM_BTN_ZR;
            if (p == 0) w->last_pad = b;
            mask |= 1u << p;
            if (w->session == WIN_NONE && dm_pad_set_player) dm_pad_set_player(p, b, ax, ay, bx, by);
        }
        haptics_apply(w);
        if (w->session == WIN_NONE && dm_pad_players) dm_pad_players(mask);
    } else if (dm_pad_players && w->session == WIN_NONE) {
        dm_pad_players(0);
    }
}

static void session_finish(NxWindow *w, int result) {
    pthread_mutex_lock(&w->session_mu);
    w->session_done = 1;
    w->session_result = result;
    if (w->session == WIN_TEXT) w->session = WIN_NONE; // late events must not edit the answer
    pthread_cond_broadcast(&w->session_cv);
    pthread_mutex_unlock(&w->session_mu);
}

static void text_append(NxWindow *w, const char *s) {
    if (!w->text_buf || !s) return;
    size_t n = strlen(s);
    if (w->text_len + n > w->text_cap) n = w->text_cap - w->text_len;
    memcpy(w->text_buf + w->text_len, s, n);
    w->text_len += n;
    w->text_buf[w->text_len] = '\0';
}

static void text_pop_codepoint(NxWindow *w) {
    if (!w->text_buf || !w->text_len) return;
    size_t n = w->text_len - 1;
    while (n > 0 && ((unsigned char)w->text_buf[n] & 0xC0) == 0x80) n--;
    w->text_len = n;
    w->text_buf[n] = '\0';
}

static void handle_event(NxWindow *w, const unsigned char *ev) {
    uint32_t type;
    memcpy(&type, ev, sizeof type);
    if (type == SDL_EVENT_QUIT || type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        w->should_close = 1;
        if (w->session != WIN_NONE) session_finish(w, 0); // closed as the player would
        return;
    }
    if (type == SDL_EVENT_WINDOW_FOCUS_LOST || type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        if (dm_haptics_suspend) dm_haptics_suspend(DM_HAPTICS_INTERRUPTED, type == SDL_EVENT_WINDOW_FOCUS_LOST);
    } else if (type == SDL_EVENT_KEY_DOWN) {
        int32_t scancode;
        memcpy(&scancode, ev + EV_SCANCODE_OFF, sizeof scancode);
        if (scancode == SC_RETURN) w->ev_confirm = 1;
        if (scancode == SC_ESCAPE) w->ev_cancel = 1;
        if (scancode == SC_LEFT) w->ev_left = 1;
        if (scancode == SC_RIGHT) w->ev_right = 1;
        if (w->session == WIN_TEXT) {
            if (scancode == SC_RETURN) session_finish(w, 1);
            else if (scancode == SC_ESCAPE) session_finish(w, 0);
            else if (scancode == SC_BACKSPACE) text_pop_codepoint(w);
        }
    } else if (type == SDL_EVENT_TEXT_INPUT && w->session == WIN_TEXT) {
        const char *text;
        memcpy(&text, ev + EV_TEXT_OFF, sizeof text);
        text_append(w, text);
    }
}

// One controller-prompt step per pump, with the levels this poll read:
// A/B on keyboard or the first SDL gamepad, Return/Escape edges from events.
static void step_ctrl(NxWindow *w) {
    if (w->session != WIN_CTRL) return;
    int joined = dm_players_reported ? dm_players_reported() : (w->npads > 0 ? 1 : 0);
    int waiting = w->npads > joined ? w->npads - joined : 0;
    uint64_t any = w->last_kb | w->last_pad;
    int a = (any & (DM_BTN_A | DM_BTN_PLUS)) != 0;
    int b = (any & DM_BTN_B) != 0;
    cp_step(&w->ctrl, joined, waiting, a, b, w->ev_confirm, w->ev_cancel);
    w->ev_confirm = w->ev_cancel = 0;
    if (w->ctrl.phase == CP_SETTLE && !w->session_done) session_finish(w, w->ctrl.ok);
    if (w->ctrl.phase == CP_IDLE) {
        // Settled and buttons released: the session no longer blocks input.
        // The waiting thread already has its answer; just clear the mode.
        pthread_mutex_lock(&w->session_mu);
        if (w->session == WIN_CTRL) w->session = WIN_NONE;
        pthread_mutex_unlock(&w->session_mu);
        p_SDL_SetWindowTitle(w->win, w->title);
    } else {
        char line[32], title[192];
        cp_text(NULL, CP_TEXT_COUNT, &w->ctrl, line, sizeof line);
        snprintf(title, sizeof title, "%s", line);
        if (strcmp(title, w->ctrl_title)) {
            snprintf(w->ctrl_title, sizeof w->ctrl_title, "%s", title);
            p_SDL_SetWindowTitle(w->win, title);
        }
    }
}

static void step_user(NxWindow *w);
static int session_begin(NxWindow *w, enum win_session mode, const char *title);
static int session_wait(NxWindow *w);
static void session_end(NxWindow *w);
static int pump_tail(NxWindow *w) {
    poll_input(w);
    step_ctrl(w);
    step_user(w);
    return !w->should_close;
}

// Account picker step (front_user_select): Left/Right cycle the entries (users, then Add user, then
// Skip), A/Return confirm, B/Escape cancel; the title bar names the current entry, as the ctrl prompt does.
// Results travel encoded as public+1 so the quit path's session_finish(0) reads back as FRONT_USER_CANCEL.
static int user_entries(NxWindow *w) { return w->user_count + (w->user_create ? 1 : 0) + (w->user_skip ? 1 : 0); }
static int user_result(NxWindow *w, int index) {
    if (index < w->user_count) return w->user_list[index].slot;
    if (w->user_create && index == w->user_count) return FRONT_USER_CREATE;
    return FRONT_USER_SKIP;
}
static void user_title(NxWindow *w) {
    char line[192];
    if (w->user_index < w->user_count)
        snprintf(line, sizeof line, "Select user: %s (Left/Right, A confirm, B cancel)", w->user_list[w->user_index].nickname);
    else if (w->user_create && w->user_index == w->user_count)
        snprintf(line, sizeof line, "Select user: Add user (Left/Right, A confirm, B cancel)");
    else
        snprintf(line, sizeof line, "Select user: Skip (Left/Right, A confirm, B cancel)");
    if (strcmp(line, w->ctrl_title)) {
        snprintf(w->ctrl_title, sizeof w->ctrl_title, "%s", line);
        p_SDL_SetWindowTitle(w->win, line);
    }
}
static void step_user(NxWindow *w) {
    if (w->session != WIN_USER) return;
    uint64_t any = w->last_kb | w->last_pad;
    uint64_t edge = any & ~w->user_prev;
    w->user_prev = any;
    int total = user_entries(w);
    if (!total) { session_finish(w, FRONT_USER_CANCEL + 1); return; }
    if ((edge & DM_BTN_LEFT) || w->ev_left) w->user_index = (w->user_index + total - 1) % total;
    else if ((edge & DM_BTN_RIGHT) || w->ev_right) w->user_index = (w->user_index + 1) % total;
    else if ((edge & (DM_BTN_A | DM_BTN_PLUS)) || w->ev_confirm) {
        session_finish(w, user_result(w, w->user_index) + 1);
        w->ev_confirm = 0;
        w->ev_left = w->ev_right = 0;
        return;
    } else if ((edge & DM_BTN_B) || w->ev_cancel) {
        session_finish(w, FRONT_USER_CANCEL + 1);
        w->ev_cancel = 0;
        w->ev_left = w->ev_right = 0;
        return;
    }
    w->ev_left = w->ev_right = 0;
    user_title(w);
}

int nx_window_user_select(NxWindow *w, const front_user *users, int count, int allow_create, int allow_skip) {
    if (!w || count < 0 || (count > 0 && !users)) return -1;
    w->user_list = users;
    w->user_count = count;
    w->user_create = !!allow_create;
    w->user_skip = !!allow_skip;
    if (!user_entries(w)) return -1;
    w->user_prev = 0;   // a direction already held at entry steps once, like a fresh press (the first pump edges it)
    w->user_index = front_user_default_index(users, count, allow_create);
    if (w->user_index < 0) w->user_index = 0;
    w->ctrl_title[0] = '\0';
    if (session_begin(w, WIN_USER, NULL) != 0) return -1;
    user_title(w);
    int encoded = session_wait(w);
    session_end(w);
    pthread_mutex_lock(&w->session_mu);
    if (w->session == WIN_USER) w->session = WIN_NONE;
    pthread_mutex_unlock(&w->session_mu);
    w->user_list = NULL;
    return encoded - 1;
}

int nx_window_poll(NxWindow *w) {
    if (!w) return 0;
    _Alignas(uint64_t) unsigned char ev[256];
    while (p_SDL_PollEvent(ev)) handle_event(w, ev);
    return pump_tail(w);
}

int nx_window_wait(NxWindow *w, int ms) {
    if (!w) return 0;
    _Alignas(uint64_t) unsigned char ev[256];
    if (p_SDL_WaitEventTimeout(ev, ms > 0 ? ms : 0)) {
        handle_event(w, ev);
        while (p_SDL_PollEvent(ev)) handle_event(w, ev);
    }
    return pump_tail(w);
}

static int session_begin(NxWindow *w, enum win_session mode, const char *title) {
    pthread_mutex_lock(&w->session_mu);
    if (w->session != WIN_NONE) { pthread_mutex_unlock(&w->session_mu); return -1; }
    w->session = mode;
    w->session_done = 0;
    w->session_result = 0;
    w->ev_confirm = w->ev_cancel = w->ev_left = w->ev_right = 0;
    pthread_mutex_unlock(&w->session_mu);
    if (title && *title) p_SDL_SetWindowTitle(w->win, title);
    return 0;
}

static int session_wait(NxWindow *w) {
    pthread_mutex_lock(&w->session_mu);
    while (!w->session_done && !w->should_close) pthread_cond_wait(&w->session_cv, &w->session_mu);
    int r = w->session_done ? w->session_result : 0;
    if (w->session == WIN_TEXT) w->session = WIN_NONE;
    pthread_mutex_unlock(&w->session_mu);
    return r;
}

static void session_end(NxWindow *w) {
    pthread_mutex_lock(&w->session_mu);
    if (w->session == WIN_TEXT) w->session = WIN_NONE;
    pthread_mutex_unlock(&w->session_mu);
    p_SDL_SetWindowTitle(w->win, w->title);
}

int nx_window_text_input(NxWindow *w, const char *title, const char *initial, char *out, int out_cap) {
    if (!w || !out || out_cap <= 0) return -1;
    out[0] = '\0';
    char prompt[192];
    snprintf(prompt, sizeof prompt, "%s", title && *title ? title : "Type, then Return (Escape cancels)");
    // Claim the session and allocate its buffer under the same lock hold, so
    // the pump never appends into a buffer being replaced.
    pthread_mutex_lock(&w->session_mu);
    if (w->session != WIN_NONE) { pthread_mutex_unlock(&w->session_mu); return -1; }
    free(w->text_buf);
    w->text_cap = (size_t)out_cap - 1;
    w->text_buf = malloc(w->text_cap + 1);
    if (!w->text_buf) { pthread_mutex_unlock(&w->session_mu); return -1; }
    w->text_len = 0;
    w->text_buf[0] = '\0';
    text_append(w, initial ? initial : "");
    w->session = WIN_TEXT;
    w->session_done = 0;
    w->session_result = 0;
    w->ev_confirm = w->ev_cancel = 0;
    pthread_mutex_unlock(&w->session_mu);
    p_SDL_SetWindowTitle(w->win, prompt);
    p_SDL_StartTextInput(w->win);
    int r = session_wait(w);
    p_SDL_StopTextInput(w->win);
    if (r > 0) {
        size_t n = w->text_len < (size_t)out_cap - 1 ? w->text_len : (size_t)out_cap - 1;
        memcpy(out, w->text_buf, n);
        out[n] = '\0';
    }
    session_end(w);
    return r > 0 ? 1 : 0;
}

int nx_window_ctrl_prompt(NxWindow *w, int min_players, int max_players) {
    if (!w || min_players < 1) return -1;
    int joined = dm_players_reported ? dm_players_reported() : (w->npads > 0 ? 1 : 0);
    uint64_t any = w->last_kb | w->last_pad;
    pthread_mutex_lock(&w->session_mu);
    if (w->session != WIN_NONE) { pthread_mutex_unlock(&w->session_mu); return -1; }
    pthread_mutex_unlock(&w->session_mu);
    cp_open(&w->ctrl, min_players, max_players, joined,
            (any & (DM_BTN_A | DM_BTN_PLUS)) != 0, (any & DM_BTN_B) != 0);
    char line[64], title[192];
    cp_text(NULL, CP_TEXT_TITLE, &w->ctrl, line, sizeof line);
    snprintf(title, sizeof title, "%s", line);
    if (session_begin(w, WIN_CTRL, title) != 0) return -1;
    int r = session_wait(w); // answered at CP_SETTLE; input stays blocked until CP_IDLE
    if (w->ctrl.phase == CP_IDLE) session_end(w);
    return r > 0 ? 1 : 0;
}

void nx_window_resize(NxWindow *w, int width, int height) {
    if (w && w->win && width > 0 && height > 0) p_SDL_SetWindowSize(w->win, width, height);
}

void nx_window_size(NxWindow *w, int *width, int *height) {
    int a = 0, b = 0;
    if (w && w->win) p_SDL_GetWindowSizeInPixels(w->win, &a, &b);
    if (width) *width = a;
    if (height) *height = b;
}

void nx_window_set_title(NxWindow *w, const char *title) {
    if (w && w->win && title) p_SDL_SetWindowTitle(w->win, title);
}

VkSurfaceKHR nx_window_vulkan_surface(NxWindow *w, VkInstance instance) {
    if (!w || !w->win || !w->vulkan) return VK_NULL_HANDLE;
    VkSurfaceKHR s = VK_NULL_HANDLE;
    if (!p_SDL_Vulkan_CreateSurface(w->win, instance, NULL, &s)) {
        NX_LOGE("SDL_Vulkan_CreateSurface failed: %s", p_SDL_GetError());
        return VK_NULL_HANDLE;
    }
    return s;
}

int nx_window_vulkan_extensions(NxWindow *w, unsigned *count, const char *const **names) {
    if (!w || !w->win || !w->vulkan) return -1;
    uint32_t extension_count = 0;
    const char *const *extensions = p_SDL_Vulkan_GetInstanceExtensions(&extension_count);
    if (!extensions) {
        NX_LOGE("SDL_Vulkan_GetInstanceExtensions failed: %s", p_SDL_GetError());
        return -1;
    }
    *count = extension_count;
    *names = extensions;
    return 0;
}

void *nx_window_native_handle(NxWindow *w) { return w ? w->win : NULL; }
const char *nx_window_backend(NxWindow *w) { return w ? w->backend : "none"; }
