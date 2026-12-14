// Linux front end. SDL owns the window and input loop on the main thread.
// A session without a window runs the guest on the calling thread.
#include "hle.h"
#include "front.h"
#include "dm_lan_peers.h"   // dm_lan_hooks (Linux LAN discovery, lan_discovery_linux.c)
#include "net_socket.h"     // dm_net_set_lan_hooks
#include "platform/linux/nx_platform.h"
#include "platform/linux/nx_window.h"
#include "graphics/vkapi/vk_api.h"
#include "dm.h"
#include "session_events.h"
#include <pthread.h>
#include <stdatomic.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void (*front_progress_hook)(const char *title, long done, long total) = NULL;

static NxWindow *g_window;
static NxWindow *g_run_window;
static _Atomic int g_guest_done;
static void *guest_thread(void *arg) {
    void (*guest)(void) = arg;
    guest();
    atomic_store_explicit(&g_guest_done, 1, memory_order_release);
    return NULL;
}

void front_run(void (*guest)(void)) {
    dm_net_set_lan_hooks(dm_lan_hooks());   // DM_NETWORK=lan discovery (no-op unless DM_NETWORK=lan)
    { const char *base = getenv("DM_ROOT"); const char *title = getenv("DM_TITLE_ID");
      if (!title) title = getenv("DM_GAME");
      dm_session_events_init(base && *base ? base : ".", title, 1);
      dm_session_events_start(); }
    /* The Vulkan interception layer needs the surface before the guest creates
       its VI surface. A desktop session gets a real SDL3 window; a headless
       session (SSH, tests) runs the guest on the calling thread. A title that
       imports eglGetDisplay renders through OpenGL instead (hle_gl_linux.c):
       its window carries no Vulkan surface, and the guest's own swap presents. */
    int gl_title = dm_game_imports("eglGetDisplay") != 0;
#ifndef DM_GAME_OPMODE
#define DM_GAME_OPMODE 1
#endif
    // The window defaults to the profile operation mode's output: docked (console) games start at 1920x1080, handheld at
    // 1280x720. The swapchain follows the window, so a docked game no longer presents into a 720p window by default.
    g_run_window = nx_window_create(DM_GAME_NAME, DM_GAME_OPMODE ? 1920 : 1280, DM_GAME_OPMODE ? 1080 : 720, gl_title ? 0 : 1, 1);
    if (!g_run_window) {
        NX_LOGW("frontend: no window; the guest runs headless (Vulkan titles will not present)");
        guest();
        return;
    }
    if (gl_title) NX_LOGI("frontend: OpenGL title (eglGetDisplay import); presenting through host EGL, no Vulkan surface");
    else nx_vkapi_set_window(g_run_window);
    nx_vkapi_set_present_hook(dm_guest_frame_tick);
    nx_web_prepare();   // WebKitGTK for the web applet (no-op stand-in when the libraries or display are absent)
    g_window = g_run_window;
    atomic_store(&g_guest_done, 0);
    pthread_t th;
    if (pthread_create(&th, NULL, guest_thread, (void *)guest) != 0) {
        NX_LOGE("frontend: cannot start the guest thread; running it on the main thread");
        g_window = NULL;
        if (!gl_title) nx_vkapi_set_window(NULL);
        nx_window_destroy(g_run_window); g_run_window = NULL;
        guest();
        return;
    }
    // Block in the event wait (16 ms cadence keeps keyboard/gamepad state
    // fresh and feeds any modal prompt session a running applet opened).
    while (!atomic_load_explicit(&g_guest_done, memory_order_acquire) && nx_window_wait(g_run_window, 16)) {
        nx_web_pump();
    }
    nx_web_pump();
    if (atomic_load_explicit(&g_guest_done, memory_order_acquire)) {
        pthread_join(th, NULL);
        NX_LOGI("frontend: guest returned; shutting the host down");
        dm_host_shutdown("guest returned");
    } else {
        NX_LOGI("frontend: window closed; shutting the host down");
        // The guest may still have Vulkan work using this window during shutdown.
        dm_host_shutdown("window closed");
    }
}

void *front_metal_layer(void) { return NULL; }
int front_screen_max_fps(void) { return 60; }
int front_display_pixels(int *w, int *h) {
    if (!g_run_window) return 0;
    int a = 0, b = 0;
    nx_window_size(g_run_window, &a, &b);
    if (a <= 0 || b <= 0) return 0;
    if (w) *w = a;
    if (h) *h = b;
    return 1;
}
int front_screen_variable_refresh(void) { return 0; }
void front_screen_match(int fps) { (void)fps; }
void front_picture_shape(int w, int h) { (void)w; (void)h; }
void front_progress(const char *title, long done, long total) {
    if (title) NX_LOGI("prepare: %s (%ld/%ld)", title, done, total);
}
int front_text_input(const char *title, const char *sub, const char *guide, const char *initial, int max_chars, char *out, int out_cap) {
    (void)sub; (void)guide; (void)max_chars;
    if (!g_run_window) { NX_LOGW("software keyboard: no window"); return -1; }
    // The window prompt is a plain text box: the title bar carries the
    // prompt, Return confirms, Escape cancels (nx_window_text_input).
    char prompt[192];
    const char *t = title && *title ? title : "Text input";
    snprintf(prompt, sizeof prompt, "%s: type, then Return (Escape cancels)", t);
    return nx_window_text_input(g_run_window, prompt, initial, out, out_cap);
}
int front_ctrl_support(int min, int max) {
    if (!g_run_window) return -1; // no window: the host answers as the player closing it
    NX_LOGI("controller applet: %d to %d players wanted; prompt open", min, max);
    int r = nx_window_ctrl_prompt(g_run_window, min, max);
    NX_LOGI("controller applet: prompt closed (%s)", r > 0 ? "done" : "canceled");
    return r;
}
int front_user_select(const front_user *users, int count, int allow_create, int allow_skip) {
    if (!g_run_window) return FRONT_USER_CANCEL;   // no window: cancel, never infer a user (front.h)
    int r = nx_window_user_select(g_run_window, users, count, allow_create, allow_skip);
    return r < FRONT_USER_SKIP ? FRONT_USER_CANCEL : r;
}
void front_save_failed(int err) { NX_LOGE("save write failed: errno %d", err); }
void front_gpu_lost(void) { NX_LOGE("GPU lost; the graphics device stopped responding"); }

void front_program_handoff(int index, const char *name) { NX_LOGI("program handoff: %d (%s)", index, name ? name : "?"); }

// Graphics hooks used by the service layer before the NVN backend is linked.
// They are weak so the real backend replaces them when it is built.
__attribute__((weak)) void mtl_present_layer(uint32_t w, uint32_t h) { (void)w; (void)h; }
__attribute__((weak)) void mtl_present_progress(uint64_t *queued, uint64_t *done) { if (queued) *queued = 0; if (done) *done = 0; }
__attribute__((weak)) double mtl_presented_time(uint64_t n) { (void)n; return -1; }
__attribute__((weak)) uint64_t dm_nvn_frame_count(void) { return 0; }
__attribute__((weak)) int mtl_pso_prebuild_tool(void) { return 0; }

// A window is created by the interactive launcher; expose the same object to
// the Vulkan interception layer when it exists.
NxWindow *nx_front_window(void) { return g_window; }
void nx_front_set_window(NxWindow *w) { g_window = w; }
