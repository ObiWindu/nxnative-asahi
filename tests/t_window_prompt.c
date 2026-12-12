// Modal window prompts (software keyboard, controller applet) driven by
// synthetic SDL events on the offscreen driver: the guest thread blocks in
// nx_window_text_input / nx_window_ctrl_prompt while this thread pumps.
#include "platform/linux/nx_window.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// The platform layer resolves this weakly; the app links hle_hid's. Here one
// player is always reported, so the controller prompt can settle.
int dm_players_reported(void) { return 1; }

static int (*p_push)(void *);
static unsigned char evbuf[256];

static void push_event(uint32_t type) {
    memset(evbuf, 0, sizeof evbuf);
    memcpy(evbuf, &type, 4);
    p_push(evbuf);
}
static void push_text(const char *s) {
    push_event(0x303); // SDL_EVENT_TEXT_INPUT; text pointer at offset 24
    memcpy(evbuf + 24, &s, sizeof s);
    p_push(evbuf);
}
static void push_key(int32_t scancode) {
    push_event(0x300); // SDL_EVENT_KEY_DOWN; scancode at offset 24
    memcpy(evbuf + 24, &scancode, 4);
    p_push(evbuf);
}

static NxWindow *g_win;
static char g_out[128];
static int g_text_r = -99, g_ctrl_r = -99;

static volatile int g_text_done, g_ctrl_done;

static void *text_thread(void *arg) {
    (void)arg;
    g_text_r = nx_window_text_input(g_win, "Name?", "ab", g_out, sizeof g_out);
    g_text_done = 1;
    return NULL;
}
static void *ctrl_thread(void *arg) {
    (void)arg;
    g_ctrl_r = nx_window_ctrl_prompt(g_win, 1, 1);
    g_ctrl_done = 1;
    return NULL;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Pump events until the worker thread reports done (or the deadline passes).
static void pump_until(volatile int *done, double secs) {
    double deadline = now_s() + secs;
    while (!*done && now_s() < deadline) nx_window_wait(g_win, 10);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    void *sdl = dlopen("libSDL3.so.0", RTLD_NOW);
    if (!sdl) { printf("SKIP: no libSDL3\n"); return 0; }
    *(void **)&p_push = dlsym(sdl, "SDL_PushEvent");
    if (!p_push) { printf("SKIP: no SDL_PushEvent\n"); return 0; }

    g_win = nx_window_create("prompt test", 320, 240, 1, 0);
    if (!g_win) { printf("SKIP: no window from the video driver\n"); return 0; }

    int fails = 0;
    // Text input: initial "ab", type "cd", backspace, type "e", Return.
    pthread_t th;
    g_text_done = 0;
    pthread_create(&th, NULL, text_thread, NULL);
    usleep(100 * 1000);
    push_text("cd");
    pump_until(&g_text_done, 0.3); // not done yet: no Return pushed
    push_key(42); // Backspace: drops the 'd'
    push_text("e");
    usleep(50 * 1000);
    pump_until(&g_text_done, 0.3);
    push_key(40); pump_until(&g_text_done, 3);
    pthread_join(th, NULL);
    int ok = g_text_r == 1 && !strcmp(g_out, "abce");
    printf("%s text input: r=%d out='%s' (want 1/'abce')\n", ok ? "ok" : "FAIL", g_text_r, g_out);
    fails += !ok;

    // Text input cancelled with Escape.
    g_out[0] = 0;
    g_text_done = 0;
    pthread_create(&th, NULL, text_thread, NULL);
    usleep(100 * 1000);
    push_key(41); // Escape
    pump_until(&g_text_done, 3);
    pthread_join(th, NULL);
    ok = g_text_r == 0;
    printf("%s text cancel: r=%d (want 0)\n", ok ? "ok" : "FAIL", g_text_r);
    fails += !ok;

    // Controller prompt: one player reported, max 1, Return confirms.
    g_ctrl_done = 0;
    pthread_create(&th, NULL, ctrl_thread, NULL);
    usleep(100 * 1000);
    push_key(40);
    pump_until(&g_ctrl_done, 3);
    pthread_join(th, NULL);
    ok = g_ctrl_r == 1;
    printf("%s ctrl prompt: r=%d (want 1)\n", ok ? "ok" : "FAIL", g_ctrl_r);
    fails += !ok;

    nx_window_destroy(g_win);
    printf("%s\n", fails ? "FAIL" : "all prompt checks passed");
    return fails != 0;
}
