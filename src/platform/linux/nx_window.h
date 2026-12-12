// Native window abstraction. On Linux this is SDL3 (Wayland first, X11 fallback)
// loaded at run time, so the build does not need SDL development headers and the
// application still starts with a clear diagnostic when SDL3 is absent.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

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
void nx_window_size(NxWindow *w, int *width, int *height);
void nx_window_resize(NxWindow *w, int width, int height);
void nx_window_set_title(NxWindow *w, const char *title);
VkSurfaceKHR nx_window_vulkan_surface(NxWindow *w, VkInstance instance);
int nx_window_vulkan_extensions(NxWindow *w, unsigned *count, const char *const **names);
void *nx_window_native_handle(NxWindow *w);   // SDL_Window*, for diagnostics
const char *nx_window_backend(NxWindow *w);   // "wayland", "x11", "dummy", ...
