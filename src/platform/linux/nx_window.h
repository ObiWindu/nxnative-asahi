// Native window abstraction. On Linux this is SDL3 (Wayland first, X11 fallback)
// loaded at run time, so the build does not need SDL development headers and the
// application still starts with a clear diagnostic when SDL3 is absent.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "front.h"   // front_user (account applet picker)

typedef struct NxWindow NxWindow;

NxWindow *nx_window_create(const char *title, int width, int height, int vulkan, int resizable);
void nx_window_destroy(NxWindow *w);
int nx_window_poll(NxWindow *w);              // 1 = keep running, 0 = close requested
int nx_window_wait(NxWindow *w, int ms);      // block up to ms for an event, then poll; same return
// Modal prompts driven by the window pump (the calling thread blocks; the
// thread that pumps nx_window_poll/nx_window_wait feeds the prompt). Only one
// session at a time; a second request fails. Return: 1 entered, 0 cancelled,
// -1 no session possible (busy, bad args).
int nx_window_text_input(NxWindow *w, const char *title, const char *initial, char *out, int out_cap);
int nx_window_ctrl_prompt(NxWindow *w, int min_players, int max_players);
// Account picker (front_user_select): returns a user slot, FRONT_USER_CREATE, FRONT_USER_SKIP or
// FRONT_USER_CANCEL; -1 when no session was possible (busy, nothing to offer), which the caller maps to cancel.
int nx_window_user_select(NxWindow *w, const front_user *users, int count, int allow_create, int allow_skip);
// Web applet (nx_web_webkit.c): prepare once on the front thread before the guest starts (0 = WebKitGTK
// ready), available without a window check by callers, and pump each front_run loop turn.
int nx_web_prepare(void);
int nx_web_available(void);
void nx_web_pump(void);
NxWindow *nx_front_window(void);   // the front end's window (nx_front.c), for the EGL window surface (hle_gl_linux.c)
void nx_window_size(NxWindow *w, int *width, int *height);
void nx_window_resize(NxWindow *w, int width, int height);
void nx_window_set_title(NxWindow *w, const char *title);
VkSurfaceKHR nx_window_vulkan_surface(NxWindow *w, VkInstance instance);
int nx_window_vulkan_extensions(NxWindow *w, unsigned *count, const char *const **names);
void *nx_window_native_handle(NxWindow *w);   // SDL_Window*, for diagnostics
const char *nx_window_backend(NxWindow *w);   // "wayland", "x11", "dummy", ...
