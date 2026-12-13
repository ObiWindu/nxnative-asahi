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

static NxWindow *g_win;
static int (*p_push)(void *);
static uint32_t (*p_window_id)(void *);
static unsigned char evbuf[256];

static void push_event(uint32_t type) {
    memset(evbuf, 0, sizeof evbuf);
    memcpy(evbuf, &type, 4);
    if (g_win && p_window_id) {   // SDL only updates keyboard state from events for the focus window
        uint32_t wid = p_window_id(nx_window_native_handle(g_win));
        memcpy(evbuf + 16, &wid, 4);
    }
    p_push(evbuf);
}
static void push_text(const char *s) {
    push_event(0x303); // SDL_EVENT_TEXT_INPUT; text pointer at offset 24
    memcpy(evbuf + 24, &s, sizeof s);
    p_push(evbuf);
}
static void set_keycode(int32_t scancode) {   // SDL updates its keyboard state from the event's key field too (offset 28)
    uint32_t key = 0;
    if (scancode == 40) key = 13;                       // Return
    else if (scancode == 41) key = 27;                  // Escape
    else if (scancode == 79) key = (1u << 30) | 79;     // Right
    else if (scancode == 80) key = (1u << 30) | 80;     // Left
    memcpy(evbuf + 28, &key, 4);
}
static void push_key(int32_t scancode) {
    push_event(0x300); // SDL_EVENT_KEY_DOWN; scancode at offset 24
    memcpy(evbuf + 24, &scancode, 4);
    set_keycode(scancode);
    p_push(evbuf);
}
static void push_key_up(int32_t scancode) {
    push_event(0x301); // SDL_EVENT_KEY_UP
    memcpy(evbuf + 24, &scancode, 4);
    set_keycode(scancode);
    p_push(evbuf);
}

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

static const front_user g_users[2] = { { 3, 0, "Ada" }, { 5, 1, "Ben" } };
static int g_user_r = -99;
static volatile int g_user_done;
static void *user_thread(void *arg) {
    (void)arg;
    g_user_r = nx_window_user_select(g_win, g_users, 2, 1, 1);
    g_user_done = 1;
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
static void press(volatile int *done, int32_t scancode) {   // a full key tap: down edge, then release so the next tap edges again
    push_key(scancode);
    pump_until(done, 0.15);
    push_key_up(scancode);
    pump_until(done, 0.15);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    void *sdl = dlopen("libSDL3.so.0", RTLD_NOW);
    if (!sdl) { printf("SKIP: no libSDL3\n"); return 0; }
    *(void **)&p_push = dlsym(sdl, "SDL_PushEvent");
    if (!p_push) { printf("SKIP: no SDL_PushEvent\n"); return 0; }
    *(void **)&p_window_id = dlsym(sdl, "SDL_GetWindowID");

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

    // User picker: default Ada (first not open), Right to Ben, Right to Add user, Left back, Return picks Ben's slot 5.
    g_user_done = 0;
    pthread_create(&th, NULL, user_thread, NULL);
    usleep(250 * 1000);
    press(&g_user_done, 79);   // Right: Ada -> Ben
    press(&g_user_done, 79);   // Right: Ben -> Add user
    press(&g_user_done, 80);   // Left: Add user -> Ben
    press(&g_user_done, 40);   // Return confirms
    pump_until(&g_user_done, 3);
    pthread_join(th, NULL);
    ok = g_user_r == 5;
    printf("%s user select: r=%d (want 5)\n", ok ? "ok" : "FAIL", g_user_r);
    fails += !ok;

    // User picker skipped: default Ada, Right x3 lands on Skip, Return.
    g_user_done = 0;
    pthread_create(&th, NULL, user_thread, NULL);
    usleep(250 * 1000);
    press(&g_user_done, 79);
    press(&g_user_done, 79);
    press(&g_user_done, 79);   // Skip
    press(&g_user_done, 40);
    pump_until(&g_user_done, 3);
    pthread_join(th, NULL);
    ok = g_user_r == FRONT_USER_SKIP;
    printf("%s user skip: r=%d (want %d)\n", ok ? "ok" : "FAIL", g_user_r, FRONT_USER_SKIP);
    fails += !ok;

    // User picker cancelled with Escape.
    g_user_done = 0;
    pthread_create(&th, NULL, user_thread, NULL);
    usleep(250 * 1000);
    press(&g_user_done, 41);   // Escape
    pump_until(&g_user_done, 3);
    pthread_join(th, NULL);
    ok = g_user_r == FRONT_USER_CANCEL;
    printf("%s user cancel: r=%d (want %d)\n", ok ? "ok" : "FAIL", g_user_r, FRONT_USER_CANCEL);
    fails += !ok;

    nx_window_destroy(g_win);
    printf("%s\n", fails ? "FAIL" : "all prompt checks passed");
    return fails != 0;
}
