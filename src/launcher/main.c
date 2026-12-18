// nxnative-launcher: the Asahi Linux front end. It lists the game profiles it
// can find, shows what each needs, edits the player settings, manages local
// saves, and starts the runtime with the right environment.
//
// SDL3 is loaded at run time (the runtime and this launcher must not require
// the SDL development package). The UI is deliberately dependency-free: a
// renderer window with SDL's built-in debug font, keyboard and gamepad.
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dmsh_chain.h"

#ifndef NXNATIVE_DEFAULT_GAMES_DIR
#define NXNATIVE_DEFAULT_GAMES_DIR ""
#endif
#ifndef NXNATIVE_VERSION
#define NXNATIVE_VERSION "0.1.0"
#endif

// ---- SDL3 ABI subset ----
typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Event { uint8_t data[64]; } SDL_Event;
typedef struct SDL_FRect { float x, y, w, h; } SDL_FRect;
typedef int SDL_Scancode;
enum { SDL_INIT_VIDEO = 0x20u };
enum {
    SDL_SCANCODE_A = 4, SDL_SCANCODE_B = 5, SDL_SCANCODE_C = 6, SDL_SCANCODE_D = 7,
    SDL_SCANCODE_E = 8, SDL_SCANCODE_F = 9, SDL_SCANCODE_G = 10, SDL_SCANCODE_H = 11,
    SDL_SCANCODE_I = 12, SDL_SCANCODE_J = 13, SDL_SCANCODE_K = 14, SDL_SCANCODE_L = 15,
    SDL_SCANCODE_M = 16, SDL_SCANCODE_N = 17, SDL_SCANCODE_O = 18, SDL_SCANCODE_P = 19,
    SDL_SCANCODE_Q = 20, SDL_SCANCODE_R = 21, SDL_SCANCODE_S = 22, SDL_SCANCODE_T = 23,
    SDL_SCANCODE_U = 24, SDL_SCANCODE_V = 25, SDL_SCANCODE_W = 26, SDL_SCANCODE_X = 27,
    SDL_SCANCODE_Y = 28, SDL_SCANCODE_Z = 29,
    SDL_SCANCODE_RETURN = 40, SDL_SCANCODE_ESCAPE = 41, SDL_SCANCODE_BACKSPACE = 42,
    SDL_SCANCODE_TAB = 43, SDL_SCANCODE_SPACE = 44,
    SDL_SCANCODE_RIGHT = 79, SDL_SCANCODE_LEFT = 80, SDL_SCANCODE_DOWN = 81, SDL_SCANCODE_UP = 82,
    SDL_SCANCODE_F1 = 58, SDL_SCANCODE_F2 = 59, SDL_SCANCODE_F3 = 60, SDL_SCANCODE_F5 = 62,
};
static SDL_Window *(*p_SDL_CreateWindow)(const char *, int, int, uint64_t);
static void (*p_SDL_DestroyWindow)(SDL_Window *);
static SDL_Renderer *(*p_SDL_CreateRenderer)(SDL_Window *, const char *);
static void (*p_SDL_DestroyRenderer)(SDL_Renderer *);
static int (*p_SDL_SetRenderDrawColor)(SDL_Renderer *, uint8_t, uint8_t, uint8_t, uint8_t);
static int (*p_SDL_RenderClear)(SDL_Renderer *);
static int (*p_SDL_RenderFillRect)(SDL_Renderer *, const SDL_FRect *);
static int (*p_SDL_RenderRect)(SDL_Renderer *, const SDL_FRect *);
static int (*p_SDL_RenderDebugText)(SDL_Renderer *, float, float, const char *);
static int (*p_SDL_RenderPresent)(SDL_Renderer *);
static int (*p_SDL_SetRenderScale)(SDL_Renderer *, float, float);
static int (*p_SDL_PollEvent)(SDL_Event *);
static const uint8_t *(*p_SDL_GetKeyboardState)(int *);
static int (*p_SDL_InitSubSystem)(uint32_t);
static void (*p_SDL_Quit)(void);
static const char *(*p_SDL_GetError)(void);
static void (*p_SDL_Delay)(uint32_t);
static int (*p_SDL_ShowSimpleMessageBox)(uint32_t, const char *, const char *, SDL_Window *);
static int (*p_SDL_GetWindowSizeInPixels)(SDL_Window *, int *, int *);
static int (*p_SDL_StartTextInput)(SDL_Window *);
static int (*p_SDL_StopTextInput)(SDL_Window *);

static void *sdl;
#define LOAD(n) do { *(void **)(&p_##n) = dlsym(sdl, #n); } while (0)

#include <dlfcn.h>

typedef struct {
    char id[32], name[160], dir[1600], runtime[1800], runtime_note[200];
    int has_files, has_runtime;
    int fps, scale_index, mute;
    int upscale_index, sharpness_index;
    int game_upscale_index, game_sharpness_index;
} game_t;

static game_t *games;
static int ngames, cgames;
static int selected, view;   // 0 list, 1 settings, 2 saves, 3 users
static int g_users_game = -1, g_user_row, g_user_edit;   // edit: 0 none, 1 add, 2 rename
static char g_user_edit_buf[64];
static int settings_row;
static char status[512];
static char root_default[1024];

static void set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(status, sizeof status, fmt, ap); va_end(ap);
}
static int has_file(const char *dir, const char *name) {
    char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, name);
    return access(p, R_OK) == 0;
}
static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static void mkdirs(const char *p) {
    char b[2048]; snprintf(b, sizeof b, "%s", p);
    for (char *q = b + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(b, 0755); *q = '/'; }
    mkdir(b, 0755);
}
static const char *cfg_root(void) {
    static char p[1200];
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && *x) snprintf(p, sizeof p, "%s/nxnative/launcher", x);
    else snprintf(p, sizeof p, "%s/.config/nxnative/launcher", getenv("HOME") ? getenv("HOME") : ".");
    mkdirs(p);
    return p;
}
static const char *data_root(void) {
    static char p[1200];
    const char *x = getenv("XDG_DATA_HOME");
    if (x && *x) snprintf(p, sizeof p, "%s/nxnative", x);
    else snprintf(p, sizeof p, "%s/.local/share/nxnative", getenv("HOME") ? getenv("HOME") : ".");
    return p;
}

static void trim(char *s) {
    char *a = s; while (*a && isspace((unsigned char)*a)) a++;
    if (a != s) memmove(s, a, strlen(a) + 1);
    size_t n = strlen(s); while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}
static int tsv_value(const char *path, const char *key, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char k[128]; snprintf(k, sizeof k, "%s", line); trim(k);
        if (strcmp(k, key)) continue;
        char *v = tab + 1; trim(v);
        snprintf(out, n, "%.*s", (int)(n ? n - 1 : 0), v);
        fclose(f);
        return 0;
    }
    fclose(f);
    return -1;
}

static void settings_path(const game_t *g, char *out, size_t n) {
    snprintf(out, n, "%s/%s.conf", cfg_root(), g->id);
}
static const char *const upscale_labels[4] = {"Standard (bilinear)", "Nearest neighbor", "Bicubic (Catmull-Rom)", "AMD FSR 1 (EASU + RCAS)"};
static const char *const upscale_values[4] = {"off", "nearest", "bicubic", "fsr1"};
static const char *const game_upscale_labels[3] = {"Game's own", "Linear (bilinear)", "AMD FSR 1 (EASU + RCAS)"};
static const char *const game_upscale_values[3] = {"game", "linear", "fsr1"};
static const char *const sharpness_labels[5] = {"0.00 (max)", "0.25 (default)", "0.50 (soft)", "1.00 (softer)", "2.00 (very soft)"};
static const float sharpness_values[5] = {0.0f, 0.25f, 0.5f, 1.0f, 2.0f};
static const char *upscale_label(int i) { return upscale_labels[i < 0 ? 0 : i > 3 ? 3 : i]; }
static const char *game_upscale_label(int i) { return game_upscale_labels[i < 0 ? 0 : i > 2 ? 2 : i]; }
static const char *sharpness_label(int i) { return sharpness_labels[i < 0 ? 1 : i > 4 ? 4 : i]; }
static void settings_load(game_t *g) {
    g->fps = 0; g->scale_index = 0; g->mute = 0;   // default: game's own frame rate, 1.0, sound on
    g->upscale_index = 0; g->sharpness_index = 1;  // Standard upscale, FSR 1 sharpness 0.25 stops
    g->game_upscale_index = 0; g->game_sharpness_index = 1;  // Game's own upscaler, FSR 1 sharpness 0.25 stops
    char p[1300], line[256];
    settings_path(g, p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char k[64], v[64];
        if (sscanf(line, "%63[^=]=%63s", k, v) == 2) {
            if (!strcmp(k, "fps")) g->fps = atoi(v);
            else if (!strcmp(k, "scale")) g->scale_index = atoi(v);
            else if (!strcmp(k, "mute")) g->mute = atoi(v);
            else if (!strcmp(k, "upscale")) g->upscale_index = atoi(v);
            else if (!strcmp(k, "sharpness")) g->sharpness_index = atoi(v);
            else if (!strcmp(k, "game_upscale")) g->game_upscale_index = atoi(v);
            else if (!strcmp(k, "game_sharpness")) g->game_sharpness_index = atoi(v);
        }
    }
    fclose(f);
    if (g->upscale_index < 0 || g->upscale_index > 3) g->upscale_index = 0;
    if (g->sharpness_index < 0 || g->sharpness_index > 4) g->sharpness_index = 1;
    if (g->game_upscale_index < 0 || g->game_upscale_index > 2) g->game_upscale_index = 0;
    if (g->game_sharpness_index < 0 || g->game_sharpness_index > 4) g->game_sharpness_index = 1;
}
static void settings_save(const game_t *g) {
    char p[1300];
    settings_path(g, p, sizeof p);
    FILE *f = fopen(p, "w");
    if (!f) { set_status("Cannot write %s", p); return; }
    fprintf(f, "fps=%d\nscale=%d\nmute=%d\nupscale=%d\nsharpness=%d\ngame_upscale=%d\ngame_sharpness=%d\n",
            g->fps, g->scale_index, g->mute, g->upscale_index, g->sharpness_index,
            g->game_upscale_index, g->game_sharpness_index);
    fclose(f);
    set_status("Settings saved");
}
static const char *fps_label(int v) {
    return v == 0 ? "Game's own" : v == 30 ? "30 fps" : v == 60 ? "60 fps" : "120 fps";
}
static const int fps_values[4] = {0, 30, 60, 120};
static const char *scale_label(int i) {
    static const char *l[5] = {"1.00 (native)", "0.90", "0.75", "0.67", "0.50"};
    return l[i < 0 ? 4 : i > 4 ? 4 : i];
}
static const float scale_values[5] = {1.0f, 0.9f, 0.75f, 0.67f, 0.5f};

// ---- local users (the native counterpart of LauncherUsers.swift's account picker) ----
// The registry is the host's <DM_SAVE>.users file (dm/host/hle_account_users.c is the format authority:
// "nxnative-users-1 %02x" plus optional "name <1..8> <nick>" lines in v2); it is read and written here
// with the same strictness, so a registry this launcher writes parses in the runtime and vice versa. The
// chosen user is the launcher's own preference (<cfg>/launcher.conf user=<1..8>), passed to the game as
// DM_USER at launch; a DM_USER already in the environment (or the game's nxnative.env) fixes the user and
// disables picking, exactly as the Swift picker's fixedEnv does.
enum { MAX_USERS = 8, NICK_MAX = 32 };
typedef struct { unsigned mask; char nick[MAX_USERS][NICK_MAX + 1]; int corrupt; } users_t;

static int nick_valid(const char *nick) {
    if (!nick || !*nick) return 0;
    size_t len = strlen(nick);
    if (len > NICK_MAX) return 0;
    if (nick[0] == ' ' || nick[len - 1] == ' ') return 0;
    const unsigned char *s = (const unsigned char *)nick;
    for (size_t i = 0; i < len; ) {
        unsigned char c = s[i];
        if (c < 0x80) {
            if (c < 0x20 || c == 0x7f) return 0;
            i++;
        } else if ((c & 0xe0) == 0xc0) {
            if (i + 1 >= len || (s[i + 1] & 0xc0) != 0x80) return 0;
            uint32_t cp = ((uint32_t)(c & 0x1f) << 6) | (s[i + 1] & 0x3f);
            if (cp < 0x80) return 0;
            i += 2;
        } else if ((c & 0xf0) == 0xe0) {
            if (i + 2 >= len || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80) return 0;
            uint32_t cp = ((uint32_t)(c & 0x0f) << 12) | ((uint32_t)(s[i + 1] & 0x3f) << 6) | (s[i + 2] & 0x3f);
            if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
            i += 3;
        } else if ((c & 0xf8) == 0xf0) {
            if (i + 3 >= len || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80) return 0;
            uint32_t cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3f) << 12) |
                          ((uint32_t)(s[i + 2] & 0x3f) << 6) | (s[i + 3] & 0x3f);
            if (cp < 0x10000 || cp > 0x10ffff) return 0;
            i += 4;
        } else return 0;
    }
    return 1;
}
static int parse_user_env(const char *v) {
    if (!v || !*v) return -1;
    if (v[0] < '1' || v[0] > '0' + MAX_USERS || v[1] != '\0') return -1;
    return v[0] - '1';
}
static void users_path(const game_t *g, char *out, size_t n) {
    snprintf(out, n, "%s/save.users", g->dir);
}
static int users_parse_buf(const char *buf, size_t total, users_t *u) {
    memset(u, 0, sizeof *u);
    if (!total || memchr(buf, 0, total)) return 0;
    const char *p = buf, *end = buf + total;
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);
    if (!len || len >= 256) return 0;
    char line[256];
    memcpy(line, p, len);
    while (len && line[len - 1] == '\r') len--;
    line[len] = 0;
    unsigned mask = 0; char extra = 0;
    int version = 0;
    if (sscanf(line, "nxnative-users-1 %x %c", &mask, &extra) == 1) version = 1;
    else if (sscanf(line, "nxnative-users-2 %x %c", &mask, &extra) == 1) version = 2;
    else return 0;
    if (!(mask & 1u) || mask >= (1u << MAX_USERS)) return 0;
    unsigned seen_name = 0;
    p = nl ? nl + 1 : end;
    while (p < end) {
        nl = memchr(p, '\n', (size_t)(end - p));
        size_t l = nl ? (size_t)(nl - p) : (size_t)(end - p);
        p = nl ? nl + 1 : end;
        if (l >= sizeof line) return 0;
        memcpy(line, (nl ? nl : end) - l, l);
        while (l && line[l - 1] == '\r') l--;
        line[l] = 0;
        if (!l || version < 2) return 0;
        if (strncmp(line, "name ", 5) != 0) return 0;
        if (line[5] < '1' || line[5] > '0' + MAX_USERS || line[6] != ' ') return 0;
        int slot = line[5] - '1';
        if (!(mask & (1u << slot)) || (seen_name & (1u << slot))) return 0;
        const char *nick = line + 7;
        if (!nick_valid(nick)) return 0;
        snprintf(u->nick[slot], sizeof u->nick[slot], "%s", nick);
        seen_name |= 1u << slot;
    }
    u->mask = mask;
    return 1;
}
static users_t g_users;
static void users_load(const game_t *g, users_t *u) {
    memset(u, 0, sizeof *u);
    u->mask = 1;
    char path[1500];
    users_path(g, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;   // missing registry: User 1 only, as the host reads it
    char buf[2048];
    size_t got = fread(buf, 1, sizeof buf, f);
    int extra = got == sizeof buf && fgetc(f) != EOF;
    fclose(f);
    users_t parsed;
    if (extra || !users_parse_buf(buf, got, &parsed)) {
        u->mask = 0;
        u->corrupt = 1;
        return;
    }
    *u = parsed;
}
static int users_persist(const game_t *g, const users_t *u) {
    if (!u->mask) return -1;
    char path[1500], tmp[1600];
    users_path(g, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    int has_names = 0;
    for (int i = 0; i < MAX_USERS; i++) if ((u->mask & (1u << i)) && u->nick[i][0]) has_names = 1;
    char data[1024];
    int n = snprintf(data, sizeof data, "nxnative-users-%d %02x\n", has_names ? 2 : 1, u->mask);
    int ok = n > 0 && n < (int)sizeof data;
    for (int i = 0; ok && i < MAX_USERS; i++) {
        if (!((u->mask & (1u << i)) && u->nick[i][0])) continue;
        int w = snprintf(data + n, sizeof data - (size_t)n, "name %d %s\n", i + 1, u->nick[i]);
        if (w <= 0 || w >= (int)(sizeof data - (size_t)n)) ok = 0;
        else n += w;
    }
    if (ok) {
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(fd, data + off, (size_t)n - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { ok = 0; break; }
            off += (size_t)w;
        }
        if (ok && fsync(fd) != 0) ok = 0;
    }
    if (close(fd) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    return ok ? 0 : -1;
}
static const char *user_fixed_env(void) {
    const char *e = getenv("DM_USER");
    return e && *e ? e : NULL;
}
static char *user_pref_path(char *out, size_t n) {
    snprintf(out, n, "%s/launcher.conf", cfg_root());
    return out;
}
static int user_pref_slot(void) {
    char p[1400], line[256];
    FILE *f = fopen(user_pref_path(p, sizeof p), "r");
    if (!f) return -1;
    int slot = -1;
    while (fgets(line, sizeof line, f)) {
        char k[64], v[64];
        if (sscanf(line, "%63[^=]=%63s", k, v) == 2 && !strcmp(k, "user")) slot = parse_user_env(v);
    }
    fclose(f);
    return slot;
}
static void user_pref_set(int slot) {
    char p[1400];
    FILE *f = fopen(user_pref_path(p, sizeof p), "w");
    if (!f) return;
    fprintf(f, "user=%d\n", slot + 1);
    fclose(f);
}
static int users_effective_slot(const users_t *u) {
    if (!u->mask) return 0;
    const char *fixed = user_fixed_env();
    int slot = fixed ? parse_user_env(fixed) : user_pref_slot();
    return slot >= 0 && slot < MAX_USERS && (u->mask & (1u << slot)) ? slot : 0;
}
static void user_nickname(const users_t *u, int slot, char *out, size_t n) {
    if (slot == 0) {
        const char *e = getenv("DM_NICK");
        if (e && *e) { snprintf(out, n, "%s", e); return; }
    }
    if (u->nick[slot][0]) snprintf(out, n, "%s", u->nick[slot]);
    else if (slot == 0) snprintf(out, n, "Player");
    else snprintf(out, n, "Player %d", slot + 1);
}
static int users_add(users_t *u, const char *nick) {
    if (u->corrupt || !u->mask) return -1;
    if (nick && *nick && !nick_valid(nick)) return -1;
    for (int i = 1; i < MAX_USERS; i++) if (!(u->mask & (1u << i))) {
        u->mask |= 1u << i;
        snprintf(u->nick[i], sizeof u->nick[i], "%s", nick ? nick : "");
        return i;
    }
    return -1;
}
static int users_rename(users_t *u, int slot, const char *nick) {
    if (slot < 0 || slot >= MAX_USERS || u->corrupt || !(u->mask & (1u << slot))) return -1;
    if (nick && *nick && !nick_valid(nick)) return -1;
    snprintf(u->nick[slot], sizeof u->nick[slot], "%s", nick ? nick : "");
    return 0;
}

static void add_game(const char *dir, const char *profile_dir) {
    char gp[1400]; snprintf(gp, sizeof gp, "%s/game.tsv", profile_dir);
    char id[64] = "", name[256] = "";
    if (tsv_value(gp, "title_id", id, sizeof id)) return;
    if (tsv_value(gp, "name", name, sizeof name)) snprintf(name, sizeof name, "%s", id);
    for (int i = 0; i < ngames; i++) if (!strcmp(games[i].id, id)) return;
    if (ngames == cgames) { cgames = cgames ? cgames * 2 : 64; games = realloc(games, (size_t)cgames * sizeof *games); }
    game_t *g = &games[ngames++]; memset(g, 0, sizeof *g);
    snprintf(g->id, sizeof g->id, "%s", id);
    snprintf(g->name, sizeof g->name, "%s", name);
    snprintf(g->dir, sizeof g->dir, "%s", dir);
    g->has_files = has_file(dir, "romfs") || has_file(dir, "main.patched.bin") || has_file(dir, "main.nso") || has_file(dir, "main");
    // The runtime for this profile: an explicitly provided one, a per-game
    // binary beside the launcher, or the generic runtime.
    const char *rt = getenv("NXNATIVE_RUNTIME");
    if (rt && *rt) snprintf(g->runtime, sizeof g->runtime, "%s", rt);
    else {
        char exe[1024]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) { exe[n] = 0; char *slash = strrchr(exe, '/'); if (slash) *slash = 0; }
        else snprintf(exe, sizeof exe, ".");
        const char *rd = getenv("NXNATIVE_RUNTIME_DIR");
        const char *cand[4];
        static char a[1200], b[1200], c[1200];
        snprintf(a, sizeof a, "%s/nxnative-%s", rd && *rd ? rd : exe, id);
        snprintf(b, sizeof b, "%s/nxnative-asahi", rd && *rd ? rd : exe);
        snprintf(c, sizeof c, "%s/nxnative-%s", exe, id);
        cand[0] = a; cand[1] = c; cand[2] = b; cand[3] = NULL;
        for (int k = 0; cand[k]; k++) if (access(cand[k], X_OK) == 0) { snprintf(g->runtime, sizeof g->runtime, "%s", cand[k]); break; }
        if (!g->runtime[0]) {
            const char *path = getenv("PATH"); char *copy = path ? strdup(path) : NULL;
            for (char *t = copy ? strtok(copy, ":") : NULL; t; t = strtok(NULL, ":")) {
                char p[1200]; snprintf(p, sizeof p, "%s/nxnative-%s", t, id);
                if (access(p, X_OK) == 0) { snprintf(g->runtime, sizeof g->runtime, "%s", p); break; }
                snprintf(p, sizeof p, "%s/nxnative-asahi", t);
                if (access(p, X_OK) == 0) { snprintf(g->runtime, sizeof g->runtime, "%s", p); break; }
            }
            free(copy);
        }
    }
    g->has_runtime = g->runtime[0] != 0;
    // A generic runtime is compiled for one profile. Ask it which one; a
    // per-game binary is trusted by its name.
    if (g->has_runtime) {
        const char *base = strrchr(g->runtime, '/');
        base = base ? base + 1 : g->runtime;
        if (!strncmp(base, "nxnative-asahi", 14)) {
            char cmd[1900], line[256] = "";
            snprintf(cmd, sizeof cmd, "%s profile 2>/dev/null", g->runtime);
            FILE *pipe = popen(cmd, "r");
            if (pipe) {
                char got[256];
                while (fgets(got, sizeof got, pipe)) {
                    int hex = 0;
                    while (hex < 16 && isxdigit((unsigned char)got[hex])) hex++;
                    if (hex != 16 || got[16] != '\t') continue;
                    got[16] = 0; snprintf(line, sizeof line, "%s", got); break;
                }
                pclose(pipe);
            }
            if (line[0] && strcmp(line, g->id)) {
                g->has_runtime = 0;
                snprintf(g->runtime_note, sizeof g->runtime_note, "runtime is for %s", line);
            }
        }
    }
    settings_load(g);
}

static int cmp_game(const void *a, const void *b) {
    const game_t *x = a, *y = b;
    return strcasecmp(x->name, y->name);
}

static void scan_dir(const char *root, int depth) {
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1400]; snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (!is_dir(p)) continue;
        if (has_file(p, "game.tsv")) {
            // A profile folder: the game files may be here or in <id>_build.
            char id[64] = "";
            char gp[1500]; snprintf(gp, sizeof gp, "%s/game.tsv", p);
            if (!tsv_value(gp, "title_id", id, sizeof id)) {
                char built[1600];
                snprintf(built, sizeof built, "%s/%s_build", root, id);
                add_game(is_dir(built) ? built : p, p);
            }
            continue;
        }
        if (depth < 2) scan_dir(p, depth + 1);
    }
    closedir(d);
}

static void scan_games(void) {
    ngames = 0;
    const char *roots = getenv("NXNATIVE_GAMES_DIR");
    if ((!roots || !*roots) && is_dir("dm/games")) roots = "dm/games";   // build tree, run from the repo root
    if (!roots || !*roots) roots = NXNATIVE_DEFAULT_GAMES_DIR;
    char *copy = roots && *roots ? strdup(roots) : NULL;
    for (char *t = copy ? strtok(copy, ":") : NULL; t; t = strtok(NULL, ":")) scan_dir(t, 0);
    free(copy);
    char data[1300]; snprintf(data, sizeof data, "%s/games", data_root());
    mkdirs(data);
    scan_dir(data, 0);
    qsort(games, (size_t)ngames, sizeof *games, cmp_game);
    if (selected >= ngames) selected = ngames ? ngames - 1 : 0;
}

static char **env_build(const game_t *g, char **buf, int *n) {
    *n = 0;
    char **v = calloc(256, sizeof *v);
    if (!v) return NULL;
    char romfs[1300], save[1300], temp[1300], shaders[1300];
    snprintf(romfs, sizeof romfs, "%s/romfs", g->dir);
    snprintf(save, sizeof save, "%s/save", g->dir);
    snprintf(temp, sizeof temp, "%s/temp", g->dir);
    snprintf(shaders, sizeof shaders, "%s/shaders", g->dir);
    mkdirs(save); mkdirs(temp);
    char tmp[1800]; snprintf(tmp, sizeof tmp, "DM_ROMFS=%s", romfs); v[(*n)++] = strdup(tmp);
    snprintf(tmp, sizeof tmp, "DM_SAVE=%s", save); v[(*n)++] = strdup(tmp);
    snprintf(tmp, sizeof tmp, "DM_TEMP=%s", temp); v[(*n)++] = strdup(tmp);
    if (is_dir(shaders)) {
        char image[1600], loose[1600];
        snprintf(image, sizeof image, "%s/b-%s.img", shaders, DMSH_CHAIN);
        snprintf(loose, sizeof loose, "%s/b-%s", shaders, DMSH_CHAIN);
        const char *use = shaders;
        struct stat st;
        if (stat(image, &st) == 0 && S_ISREG(st.st_mode)) use = image;
        else if (is_dir(loose)) use = loose;
        snprintf(tmp, sizeof tmp, "NX_NVN_SHADER_CACHE=%s", use); v[(*n)++] = strdup(tmp);
    }
    if (g->fps) { snprintf(tmp, sizeof tmp, "DM_FPS_TARGET=%d", g->fps); v[(*n)++] = strdup(tmp); }
    if (g->scale_index != 0) { snprintf(tmp, sizeof tmp, "DM_RENDER_SCALE=%.2f", scale_values[g->scale_index]); v[(*n)++] = strdup(tmp); }
    if (g->upscale_index > 0 && g->upscale_index < 4) {
        snprintf(tmp, sizeof tmp, "DM_PRESENT_UPSCALE=%s", upscale_values[g->upscale_index]); v[(*n)++] = strdup(tmp);
        if (g->upscale_index == 3) {
            int si = g->sharpness_index < 0 ? 1 : g->sharpness_index > 4 ? 4 : g->sharpness_index;
            snprintf(tmp, sizeof tmp, "DM_PRESENT_SHARPNESS=%.2f", sharpness_values[si]); v[(*n)++] = strdup(tmp);
        }
    }
    if (g->game_upscale_index > 0 && g->game_upscale_index < 3) {
        snprintf(tmp, sizeof tmp, "DM_UPSCALER=%s", game_upscale_values[g->game_upscale_index]); v[(*n)++] = strdup(tmp);
        if (g->game_upscale_index == 2) {
            int si = g->game_sharpness_index < 0 ? 1 : g->game_sharpness_index > 4 ? 4 : g->game_sharpness_index;
            snprintf(tmp, sizeof tmp, "DM_UPSCALER_SHARPNESS=%.2f", sharpness_values[si]); v[(*n)++] = strdup(tmp);
        }
    }
    if (g->mute) v[(*n)++] = strdup("DM_AUDIO_MUTE=1");
    {   // the chosen user (the picker in the UI, or the launcher preference): DM_USER for slot > 0;
        // the game's nxnative.env below still wins, as it does over the preference in the picker
        users_t u; users_load(&games[selected], &u);
        int slot = users_effective_slot(&u);
        if (slot > 0) { snprintf(tmp, sizeof tmp, "DM_USER=%d", slot + 1); v[(*n)++] = strdup(tmp); }
    }
    // Per-game overrides last: a packer or the player can set anything here.
    char envfile[1400]; snprintf(envfile, sizeof envfile, "%s/nxnative.env", g->dir);
    FILE *f = fopen(envfile, "r");
    if (f) {
        char line[2048];
        while (fgets(line, sizeof line, f) && *n < 250) {
            trim(line);
            if (!line[0] || line[0] == '#') continue;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            v[(*n)++] = strdup(line);
        }
        fclose(f);
    }
    if (buf) *buf = NULL;
    return v;
}
static void env_free(char **v) { if (!v) return; for (int i = 0; v[i]; i++) free(v[i]); free(v); }

static int launch(const game_t *g, int dry_run) {
    if (!g->has_runtime) { set_status("%s: build a runtime with GAME=%s", g->runtime_note[0] ? g->runtime_note : "No runtime", g->id); return -1; }
    char **env = NULL; int ne = 0;
    env = env_build(g, NULL, &ne);
    const char *argv[8]; int ac = 0;
    argv[ac++] = g->runtime;
    argv[ac++] = "run";
    argv[ac++] = g->dir;
    argv[ac] = NULL;
    if (dry_run) {
        printf("game: %s (%s)\n", g->name, g->id);
        printf("dir: %s\nruntime: %s\ncommand:", g->dir, g->runtime);
        for (int i = 0; argv[i]; i++) printf(" %s", argv[i]);
        printf("\n");
        for (int i = 0; i < ne; i++) printf("env: %s\n", env[i]);
        env_free(env);
        return 0;
    }
    // Proxy environment entries as NAME=VALUE in the child.
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < ne; i++) putenv(env[i]);
        execv(g->runtime, (char *const *)argv);
        _exit(127);
    }
    if (pid < 0) { env_free(env); set_status("Cannot start the runtime: %s", strerror(errno)); return -1; }
    int st = 0;
    waitpid(pid, &st, 0);
    env_free(env);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 127) { set_status("Cannot execute %s", g->runtime); return -1; }
    set_status("Game exited%s", WIFEXITED(st) ? "" : " (signal)");
    return 0;
}

// ---- save management ----
static int backup_save(const game_t *g) {
    const char *names[] = {"save", "save_device"};
    int made = 0;
    for (int i = 0; i < 2; i++) {
        char src[1400]; snprintf(src, sizeof src, "%s/%s", g->dir, names[i]);
        if (!is_dir(src)) continue;
        char dst[1500]; snprintf(dst, sizeof dst, "%s.backup-%ld", src, (long)time(NULL));
        char *argv[] = {"cp", "-a", src, dst, NULL};
        pid_t pid = fork();
        if (pid == 0) { execv("/usr/bin/cp", argv); execv("/bin/cp", argv); _exit(127); }
        int st = 0; waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) made++;
    }
    if (made) set_status("Save backed up (%d folder%s)", made, made == 1 ? "" : "s");
    else set_status("No save folder to back up");
    return made ? 0 : -1;
}
// Restore the newest .backup-* sibling of save/save_device. The current folder
// is removed only after a backup exists; both commands stay inside the game
// directory.
static int restore_save(const game_t *g) {
    const char *names[] = {"save", "save_device"};
    int restored = 0;
    for (int i = 0; i < 2; i++) {
        char dir[1400]; snprintf(dir, sizeof dir, "%s", g->dir);
        char prefix[64]; snprintf(prefix, sizeof prefix, "%s.backup-", names[i]);
        DIR *d = opendir(dir);
        if (!d) continue;
        char best[1600] = "";
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, prefix, strlen(prefix))) continue;
            if (strcmp(e->d_name, best) > 0) snprintf(best, sizeof best, "%s", e->d_name);
        }
        closedir(d);
        if (!best[0]) continue;
        char src[1800], dst[1600];
        snprintf(src, sizeof src, "%s/%s", dir, best);
        snprintf(dst, sizeof dst, "%s/%s", dir, names[i]);
        char *rmv[] = {"rm", "-rf", dst, NULL};
        pid_t pid = fork();
        if (pid == 0) { execv("/usr/bin/rm", rmv); execv("/bin/rm", rmv); _exit(127); }
        int st = 0; waitpid(pid, &st, 0);
        char *cpv[] = {"cp", "-a", src, dst, NULL};
        pid = fork();
        if (pid == 0) { execv("/usr/bin/cp", cpv); execv("/bin/cp", cpv); _exit(127); }
        waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) restored++;
    }
    set_status(restored ? "Newest save backup restored" : "No save backup to restore");
    return restored ? 0 : -1;
}

static int delete_save(const game_t *g) {
    const char *names[] = {"save", "save_device"};
    int made = 0;
    for (int i = 0; i < 2; i++) {
        char src[1400]; snprintf(src, sizeof src, "%s/%s", g->dir, names[i]);
        if (!is_dir(src)) continue;
        char *argv[] = {"rm", "-rf", src, NULL};
        pid_t pid = fork();
        if (pid == 0) { execv("/usr/bin/rm", argv); execv("/bin/rm", argv); _exit(127); }
        int st = 0; waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) made++;
    }
    set_status(made ? "Save deleted" : "No save folder to delete");
    return 0;
}

// ---- drawing ----
static void rect(SDL_Renderer *r, float x, float y, float w, float h, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
    SDL_FRect q = {x, y, w, h};
    p_SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    p_SDL_RenderFillRect(r, &q);
}
static void text(SDL_Renderer *r, float x, float y, float scale, uint8_t cr, uint8_t cg, uint8_t cb, const char *s) {
    p_SDL_SetRenderScale(r, scale, scale);
    p_SDL_SetRenderDrawColor(r, cr, cg, cb, 255);
    p_SDL_RenderDebugText(r, x / scale, y / scale, s);
}

static const char *state_label(const game_t *g) {
    if (g->runtime_note[0]) return g->runtime_note;
    if (!g->has_runtime) return "runtime not built";
    if (!g->has_files) return "game files not found";
    return "ready";
}

static void draw_list(SDL_Renderer *r, int w, int h) {
    rect(r, 0, 0, (float)w, (float)h, 22, 24, 32, 255);
    rect(r, 0, 0, (float)w, 68, 30, 34, 46, 255);
    text(r, 24, 16, 2.0f, 235, 238, 250, "nxnative");
    text(r, 220, 24, 1.2f, 150, 160, 180, "native Switch games on Asahi Linux");
    text(r, (float)w - 270, 24, 1.0f, 140, 150, 170, "F1 settings   F2 saves   F3 users");
    float top = 84, row = 44;
    int visible = (int)((h - top - 110) / row);
    if (visible < 1) visible = 1;
    int first = selected >= visible ? selected - visible + 1 : 0;
    for (int i = 0; i < visible && first + i < ngames; i++) {
        game_t *g = &games[first + i];
        float y = top + row * (float)i;
        if (first + i == selected) rect(r, 16, y, (float)w - 32, row - 4, 52, 82, 124, 255);
        else rect(r, 16, y, (float)w - 32, row - 4, 32, 36, 48, 255);
        text(r, 28, y + 10, 1.4f, 235, 238, 250, g->name);
        uint8_t sr = 230, sg = 170, sb = 120;
        if (g->has_runtime && g->has_files) { sr = 140; sg = 220; sb = 150; }
        text(r, (float)w - 250, y + 12, 1.0f, sr, sg, sb, state_label(g));
    }
    if (!ngames) {
        text(r, 28, top + 10, 1.4f, 230, 180, 120, "No game profiles found.");
        text(r, 28, top + 40, 1.0f, 160, 170, 190, "Set NXNATIVE_GAMES_DIR to a folder of profiles / prepared games.");
    }
    rect(r, 0, (float)h - 96, (float)w, 96, 30, 34, 46, 255);
    if (ngames) {
        game_t *g = &games[selected];
        text(r, 24, (float)h - 78, 1.0f, 170, 180, 200, g->id);
        text(r, 24, (float)h - 56, 1.0f, 170, 180, 200, g->dir);
        text(r, (float)w - 300, (float)h - 78, 1.0f, 170, 180, 200, g->runtime[0] ? g->runtime : "no runtime found");
    }
    text(r, 24, (float)h - 28, 1.0f, 130, 140, 160, "Up/Down select   Enter play   F1 settings   F2 saves   F3 users   R rescan   Q quit");
    if (ngames) {
        users_t u; users_load(&games[selected], &u);
        int slot = users_effective_slot(&u);
        char nick[64];
        user_nickname(&u, slot, nick, sizeof nick);
        char ul[160];
        snprintf(ul, sizeof ul, "User %d: %s", slot + 1, nick);
        text(r, (float)w - 340, (float)h - 56, 1.0f, 170, 180, 200, ul);
    }
    if (status[0]) text(r, (float)w - 340, (float)h - 28, 1.0f, 240, 200, 140, status);
}

static void draw_settings(SDL_Renderer *r, int w, int h) {
    rect(r, 0, 0, (float)w, (float)h, 22, 24, 32, 255);
    rect(r, 0, 0, (float)w, 68, 30, 34, 46, 255);
    text(r, 24, 16, 2.0f, 235, 238, 250, "Settings");
    if (!ngames) return;
    game_t *g = &games[selected];
    text(r, 24, 84, 1.2f, 150, 160, 180, g->name);
    const char *rows[7], *vals[7];
    rows[0] = "Frame rate"; vals[0] = fps_label(g->fps);
    rows[1] = "Render scale"; vals[1] = scale_label(g->scale_index);
    rows[2] = "Mute audio"; vals[2] = g->mute ? "on" : "off";
    rows[3] = "Present upscaler"; vals[3] = upscale_label(g->upscale_index);
    rows[4] = "FSR 1 sharpness"; vals[4] = g->upscale_index == 3 ? sharpness_label(g->sharpness_index) : "FSR 1 only";
    rows[5] = "Game's upscaler"; vals[5] = game_upscale_label(g->game_upscale_index);
    rows[6] = "Game FSR 1 sharpness"; vals[6] = g->game_upscale_index == 2 ? sharpness_label(g->game_sharpness_index) : "FSR 1 only";
    for (int i = 0; i < 7; i++) {
        float y = 150 + 56 * (float)i;
        if (i == settings_row) rect(r, 20, y - 8, (float)w - 40, 48, 52, 82, 124, 255);
        text(r, 36, y, 1.4f, 235, 238, 250, rows[i]);
        text(r, (float)w - 300, y, 1.4f, 200, 220, 240, vals[i]);
    }
    text(r, 24, (float)h - 60, 1.0f, 130, 140, 160, "Up/Down select   Left/Right change   S save   Esc back");
    if (status[0]) text(r, 24, (float)h - 34, 1.0f, 240, 200, 140, status);
}

static void draw_saves(SDL_Renderer *r, int w, int h) {
    rect(r, 0, 0, (float)w, (float)h, 22, 24, 32, 255);
    rect(r, 0, 0, (float)w, 68, 30, 34, 46, 255);
    text(r, 24, 16, 2.0f, 235, 238, 250, "Saves");
    if (!ngames) return;
    game_t *g = &games[selected];
    text(r, 24, 84, 1.2f, 150, 160, 180, g->name);
    float y = 140;
    const char *names[] = {"save", "save_device"};
    for (int i = 0; i < 2; i++) {
        char p[1400]; snprintf(p, sizeof p, "%s/%s", g->dir, names[i]);
        text(r, 36, y, 1.2f, 220, 225, 240, names[i]);
        text(r, 260, y, 1.2f, is_dir(p) ? 150 : 120, is_dir(p) ? 220 : 140, is_dir(p) ? 160 : 160, is_dir(p) ? p : "not created yet");
        y += 40;
    }
    text(r, 24, (float)h - 90, 1.0f, 130, 140, 160, "Saves live in the prepared game folder, beside romfs and the modules.");
    text(r, 24, (float)h - 60, 1.0f, 130, 140, 160, "B backup   D delete (press twice)   Esc back");
    if (status[0]) text(r, 24, (float)h - 34, 1.0f, 240, 200, 140, status);
}

static int users_reload(int force) {
    if (!ngames) return 0;
    if (force || g_users_game != selected) {
        users_load(&games[selected], &g_users);
        g_users_game = selected;
        g_user_row = 0;
        int slot = users_effective_slot(&g_users);
        int row = 0;
        for (int i = 0; i < MAX_USERS; i++) if (g_users.mask & (1u << i)) { if (i == slot) g_user_row = row; row++; }
    }
    return g_users.mask ? 1 : 0;
}
static int users_count(void) { int n = 0; for (int i = 0; i < MAX_USERS; i++) n += !!(g_users.mask & (1u << i)); return n; }
static int users_slot_at_row(int row) {
    for (int i = 0; i < MAX_USERS; i++) if (g_users.mask & (1u << i)) { if (!row) return i; row--; }
    return 0;
}
static void draw_users(SDL_Renderer *r, int w, int h) {
    rect(r, 0, 0, (float)w, (float)h, 22, 24, 32, 255);
    rect(r, 0, 0, (float)w, 68, 30, 34, 46, 255);
    text(r, 24, 16, 2.0f, 235, 238, 250, "Users");
    if (!ngames) return;
    game_t *g = &games[selected];
    text(r, 24, 84, 1.2f, 150, 160, 180, g->name);
    int fixed = user_fixed_env() != NULL;
    int eff = users_effective_slot(&g_users);
    float y = 140;
    for (int i = 0; i < MAX_USERS; i++) {
        if (!(g_users.mask & (1u << i))) continue;
        char nick[64];
        user_nickname(&g_users, i, nick, sizeof nick);
        int dup = 0;
        for (int j = 0; j < MAX_USERS; j++) {
            if (j == i || !(g_users.mask & (1u << j))) continue;
            char other[64];
            user_nickname(&g_users, j, other, sizeof other);
            if (!strcmp(other, nick)) dup = 1;
        }
        char label[128];
        if (dup) snprintf(label, sizeof label, "%s (User %d)", nick, i + 1);
        else snprintf(label, sizeof label, "%s", nick);
        int row = 0;
        for (int j = 0; j < i; j++) row += !!(g_users.mask & (1u << j));
        if (row == g_user_row && !g_user_edit) rect(r, 20, y - 8, (float)w - 40, 44, 52, 82, 124, 255);
        text(r, 36, y, 1.4f, 235, 238, 250, i == eff ? "* " : "  ");
        text(r, 64, y, 1.4f, 235, 238, 250, label);
        y += 48;
    }
    if (!g_users.mask) text(r, 36, y, 1.2f, 230, 180, 120, "User 1");   // corrupt registry: User 1 only (Swift's fallback)
    y += 12;
    if (g_users.corrupt) text(r, 36, y, 1.0f, 230, 180, 120, "User list could not be read; using User 1.");
    else if (fixed) text(r, 36, y, 1.0f, 150, 160, 180, "User is set at launch (DM_USER); picking is disabled.");
    else text(r, 36, y, 1.0f, 150, 160, 180, "Enter selects   A add user   R rename   Esc back");
    if (g_user_edit) {
        char line[160];
        snprintf(line, sizeof line, "%s: %s_", g_user_edit == 1 ? "Add User" : "Rename User", g_user_edit_buf);
        text(r, 36, y + 36, 1.4f, 200, 220, 240, line);
        text(r, 36, y + 68, 1.0f, 150, 160, 180, "Enter save   Esc cancel   (blank: default name)");
    }
    if (status[0]) text(r, 24, (float)h - 34, 1.0f, 240, 200, 140, status);
}

static int run_ui(void) {
    sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!sdl) sdl = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
    if (!sdl) { fprintf(stderr, "SDL3 runtime not found: install the sdl3 package\n"); return 1; }
    LOAD(SDL_CreateWindow); LOAD(SDL_DestroyWindow); LOAD(SDL_CreateRenderer); LOAD(SDL_DestroyRenderer);
    LOAD(SDL_SetRenderDrawColor); LOAD(SDL_RenderClear); LOAD(SDL_RenderFillRect); LOAD(SDL_RenderRect);
    LOAD(SDL_RenderDebugText); LOAD(SDL_RenderPresent); LOAD(SDL_SetRenderScale); LOAD(SDL_PollEvent);
    LOAD(SDL_GetKeyboardState); LOAD(SDL_InitSubSystem); LOAD(SDL_Quit); LOAD(SDL_GetError);
    LOAD(SDL_Delay); LOAD(SDL_ShowSimpleMessageBox); LOAD(SDL_GetWindowSizeInPixels);
    *(void **)&p_SDL_StartTextInput = dlsym(sdl, "SDL_StartTextInput");
    *(void **)&p_SDL_StopTextInput = dlsym(sdl, "SDL_StopTextInput");
    if (!p_SDL_CreateWindow || !p_SDL_CreateRenderer || !p_SDL_RenderDebugText) {
        fprintf(stderr, "SDL3 is missing the renderer API\n"); return 1;
    }
    if (!p_SDL_InitSubSystem(SDL_INIT_VIDEO)) { fprintf(stderr, "SDL video: %s\n", p_SDL_GetError()); return 1; }
    SDL_Window *win = p_SDL_CreateWindow("nxnative", 980, 640, 0x00000020ull /* SDL_WINDOW_RESIZABLE */);
    if (!win) { fprintf(stderr, "window: %s\n", p_SDL_GetError()); return 1; }
    SDL_Renderer *ren = p_SDL_CreateRenderer(win, NULL);
    if (!ren) { fprintf(stderr, "renderer: %s\n", p_SDL_GetError()); return 1; }
    static uint8_t prev[512];
    int running = 1, quit = 0, frames = 0;
    int self_test = getenv("NXNATIVE_LAUNCHER_SELFTEST") != NULL;
    int delete_armed = 0;
    while (running) {
        int nk = 0;
        const uint8_t *ks = p_SDL_GetKeyboardState(&nk);
        SDL_Event ev;
        while (p_SDL_PollEvent(&ev)) {
            if (view == 3 && g_user_edit) {
                uint32_t type; memcpy(&type, ev.data, 4);
                if (type == 0x303) {   // SDL_EVENT_TEXT_INPUT: text at offset 16
                    const char *txt; memcpy(&txt, ev.data + 16, sizeof txt);
                    if (txt) {
                        size_t cur = strlen(g_user_edit_buf), add = strlen(txt);
                        if (cur + add >= sizeof g_user_edit_buf) add = sizeof g_user_edit_buf - 1 - cur;
                        memcpy(g_user_edit_buf + cur, txt, add);
                        g_user_edit_buf[cur + add] = 0;
                    }
                }
            }
        }
        #define PRESS(k) (nk > (k) && ks[(k)] && !prev[(k)])
        int up = PRESS(SDL_SCANCODE_UP) || PRESS(SDL_SCANCODE_W);
        int down = PRESS(SDL_SCANCODE_DOWN) || PRESS(SDL_SCANCODE_S);
        int left = PRESS(SDL_SCANCODE_LEFT) || PRESS(SDL_SCANCODE_A);
        int right = PRESS(SDL_SCANCODE_RIGHT) || PRESS(SDL_SCANCODE_D);
        int enter = PRESS(SDL_SCANCODE_RETURN) || PRESS(SDL_SCANCODE_SPACE);
        int esc = PRESS(SDL_SCANCODE_ESCAPE);
        int f1 = PRESS(SDL_SCANCODE_F1), f2 = PRESS(SDL_SCANCODE_F2), f3 = PRESS(SDL_SCANCODE_F3), f5 = PRESS(SDL_SCANCODE_F5);
        int q = PRESS(SDL_SCANCODE_Q);
        int b = PRESS(SDL_SCANCODE_B), del = PRESS(SDL_SCANCODE_D), rkey = PRESS(SDL_SCANCODE_R);
        if (nk > 0 && nk < (int)sizeof prev) memcpy(prev, ks, (size_t)nk);
        if (view == 0) {
            if (ngames) {
                if (up) selected = (selected + ngames - 1) % ngames;
                if (down) selected = (selected + 1) % ngames;
                if (enter) { launch(&games[selected], 0); }
            }
            if (f1) { view = 1; settings_row = 0; status[0] = 0; }
            if (f2) { view = 2; status[0] = 0; delete_armed = 0; }
            if (f3) { view = 3; status[0] = 0; g_user_edit = 0; users_reload(1); }
            if (f5) { scan_games(); set_status("Rescanned: %d game%s", ngames, ngames == 1 ? "" : "s"); }
            if (q || esc) running = 0;
        } else if (view == 1) {
            if (ngames) {
                if (up) settings_row = (settings_row + 6) % 7;
                if (down) settings_row = (settings_row + 1) % 7;
                game_t *g = &games[selected];
                int dir = right ? 1 : left ? -1 : 0;
                if (dir) {
                    if (settings_row == 0) {
                        int k = 0; while (k < 3 && fps_values[k] != g->fps) k++;
                        k = (k + dir + 4) % 4; g->fps = fps_values[k];
                    } else if (settings_row == 1) {
                        g->scale_index = (g->scale_index + dir + 5) % 5;
                    } else if (settings_row == 2) {
                        g->mute = !g->mute;
                    } else if (settings_row == 3) {
                        g->upscale_index = (g->upscale_index + dir + 4) % 4;
                    } else if (settings_row == 4) {
                        g->sharpness_index = (g->sharpness_index + dir + 5) % 5;
                    } else if (settings_row == 5) {
                        g->game_upscale_index = (g->game_upscale_index + dir + 3) % 3;
                    } else {
                        g->game_sharpness_index = (g->game_sharpness_index + dir + 5) % 5;
                    }
                }
            }
            if (PRESS(SDL_SCANCODE_S)) settings_save(&games[selected]);
            if (esc || f1) view = 0;
        } else if (view == 2) {
            if (b && ngames) backup_save(&games[selected]);
            if (rkey && ngames) restore_save(&games[selected]);
            if (del && ngames) {
                if (!delete_armed) { delete_armed = 1; set_status("Press D again to delete the save folders"); }
                else { delete_save(&games[selected]); delete_armed = 0; }
            }
            if (esc || f2) view = 0;
        } else if (view == 3) {
            int fixed = user_fixed_env() != NULL;
            if (g_user_edit) {
                if (PRESS(SDL_SCANCODE_BACKSPACE)) {
                    size_t n = strlen(g_user_edit_buf);
                    if (n) g_user_edit_buf[n - 1] = 0;
                }
                if (enter || esc) {
                    int commit = enter && !esc, edit = g_user_edit;
                    g_user_edit = 0;
                    if (p_SDL_StopTextInput) p_SDL_StopTextInput(win);
                    if (commit && ngames) {
                        char *name = g_user_edit_buf;
                        while (*name == ' ') name++;
                        char *end = name + strlen(name);
                        while (end > name && end[-1] == ' ') *--end = 0;
                        const char *nick = *name ? name : NULL;
                        if (nick && !nick_valid(nick)) set_status("Names are 1 to 32 UTF-8 bytes without control characters");
                        else if (edit == 1) {
                            users_t u; users_load(&games[selected], &u);
                            int slot = users_add(&u, nick);
                            if (slot < 0 || users_persist(&games[selected], &u)) set_status("The user could not be saved");
                            else { user_pref_set(slot); users_reload(1); set_status("User %d added", slot + 1); }
                        } else {
                            int slot = users_slot_at_row(g_user_row);
                            if (users_rename(&g_users, slot, nick) || users_persist(&games[selected], &g_users)) set_status("The name could not be saved");
                            else { users_reload(1); set_status("User %d renamed", slot + 1); }
                        }
                    }
                }
            } else {
                int n = users_count();
                if (up && n) g_user_row = (g_user_row + n - 1) % n;
                if (down && n) g_user_row = (g_user_row + 1) % n;
                if (enter && n && !fixed) {
                    int slot = users_slot_at_row(g_user_row);
                    user_pref_set(slot);
                    set_status(slot ? "Playing as user %d" : "Playing as User 1");
                }
                if (PRESS(SDL_SCANCODE_A) && !fixed && !g_users.corrupt) {
                    if (users_count() >= MAX_USERS) set_status("All %d user slots are taken", MAX_USERS);
                    else {
                        g_user_edit = 1;
                        g_user_edit_buf[0] = 0;
                        if (p_SDL_StartTextInput) p_SDL_StartTextInput(win);
                    }
                }
                if (rkey && !fixed && !g_users.corrupt && n) {
                    g_user_edit = 2;
                    snprintf(g_user_edit_buf, sizeof g_user_edit_buf, "%s", g_users.nick[users_slot_at_row(g_user_row)]);
                    if (p_SDL_StartTextInput) p_SDL_StartTextInput(win);
                }
                if (esc || f3) view = 0;
            }
        }
        int w = 980, h = 640;
        if (p_SDL_GetWindowSizeInPixels) p_SDL_GetWindowSizeInPixels(win, &w, &h);
        if (w <= 0 || h <= 0) { p_SDL_Delay(16); continue; }
        p_SDL_SetRenderScale(ren, 1, 1);
        if (view == 0) draw_list(ren, w, h);
        else if (view == 1) draw_settings(ren, w, h);
        else if (view == 3) draw_users(ren, w, h);
        else draw_saves(ren, w, h);
        p_SDL_RenderPresent(ren);
        frames++;
        if (self_test && frames >= 2) running = 0;
        p_SDL_Delay(16);
    }
    p_SDL_DestroyRenderer(ren);
    p_SDL_DestroyWindow(win);
    return quit ? 1 : 0;
}

static void usage(const char *a0) {
    printf("nxnative-launcher %s\n"
           "usage: %s [--list] [--dry-run <title-id>]\n"
           "  --list               print the games found and exit\n"
           "  --dry-run <id>       print the launch command and environment\n"
           "  --self-test          draw two frames and exit (for CI; use SDL_VIDEODRIVER=dummy)\n"
           "  --backup <id>         back up the game's save folders and exit\n"
           "  --delete-save <id>    delete the game's save folders and exit\n"
           "  --restore-save <id>   restore the newest backup and exit\n"
           "environment: NXNATIVE_GAMES_DIR (colon separated), NXNATIVE_RUNTIME,\n"
           "             NXNATIVE_RUNTIME_DIR\n", NXNATIVE_VERSION, a0);
}

int main(int argc, char **argv) {
    const char *def = NXNATIVE_DEFAULT_GAMES_DIR;
    snprintf(root_default, sizeof root_default, "%s", def);
    if (!getenv("NXNATIVE_GAMES_DIR") && def[0]) setenv("NXNATIVE_GAMES_DIR", def, 0);
    scan_games();
    if (argc > 1 && !strcmp(argv[1], "--help")) { usage(argv[0]); return 0; }
    if (argc > 1 && !strcmp(argv[1], "--list")) {
        for (int i = 0; i < ngames; i++) printf("%s\t%s\t%s\t%s\n", games[i].id, games[i].has_files ? "files" : "-", games[i].has_runtime ? games[i].runtime : "-", games[i].name);
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "--dry-run")) {
        for (int i = 0; i < ngames; i++) if (!strcmp(games[i].id, argv[2])) {
            int rc = launch(&games[i], 1);
            if (rc) fprintf(stderr, "%s\n", status);
            return rc ? 1 : 0;
        }
        fprintf(stderr, "no game with title id %s\n", argv[2]); return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--self-test")) {
        setenv("NXNATIVE_LAUNCHER_SELFTEST", "1", 1);
        return run_ui();
    }
    if (argc > 2 && (!strcmp(argv[1], "--backup") || !strcmp(argv[1], "--delete-save") || !strcmp(argv[1], "--restore-save"))) {
        for (int i = 0; i < ngames; i++) if (!strcmp(games[i].id, argv[2])) {
            int rc = argv[1][2] == 'b' ? backup_save(&games[i]) : argv[1][2] == 'd' ? delete_save(&games[i]) : restore_save(&games[i]);
            printf("%s\n", status);
            return rc == 0 ? 0 : 1;
        }
        fprintf(stderr, "no game with title id %s\n", argv[2]); return 1;
    }
    if (argc > 2 && (!strcmp(argv[1], "--users") || !strcmp(argv[1], "--add-user") || !strcmp(argv[1], "--rename-user") || !strcmp(argv[1], "--set-user"))) {
        game_t *g = NULL;
        for (int i = 0; i < ngames; i++) if (!strcmp(games[i].id, argv[2])) g = &games[i];
        if (!g) { fprintf(stderr, "no game with title id %s\n", argv[2]); return 1; }
        users_t u;
        users_load(&games[selected], &u);
        if (!strcmp(argv[1], "--users")) {
            int eff = users_effective_slot(&u);
            if (u.corrupt || !u.mask) { printf("0\t(corrupt registry; using User 1)\n"); return 0; }
            for (int i = 0; i < MAX_USERS; i++) if (u.mask & (1u << i)) {
                char nick[64];
                user_nickname(&u, i, nick, sizeof nick);
                printf("%d\t%s%s\n", i, nick, i == eff ? "\t(selected)" : "");
            }
            return 0;
        }
        if (!strcmp(argv[1], "--add-user")) {
            const char *nick = argc > 3 ? argv[3] : NULL;
            int slot = users_add(&u, nick);
            if (slot < 0 || users_persist(g, &u)) { fprintf(stderr, "could not add user\n"); return 1; }
            user_pref_set(slot);
            printf("added user %d\n", slot + 1);
            return 0;
        }
        if (!strcmp(argv[1], "--rename-user")) {
            if (argc < 4) { fprintf(stderr, "usage: --rename-user <title-id> <1..8> [name]\n"); return 1; }
            int slot = parse_user_env(argv[3]);
            if (slot < 0 || users_rename(&u, slot, argc > 4 ? argv[4] : NULL) || users_persist(g, &u)) { fprintf(stderr, "could not rename user %s\n", argv[3]); return 1; }
            printf("renamed user %d\n", slot + 1);
            return 0;
        }
        // --set-user
        if (argc < 4) { fprintf(stderr, "usage: --set-user <title-id> <1..8>\n"); return 1; }
        int slot = parse_user_env(argv[3]);
        if (slot < 0 || !(u.mask & (1u << slot))) { fprintf(stderr, "user %s is not registered\n", argv[3]); return 1; }
        user_pref_set(slot);
        printf("user %d selected\n", slot + 1);
        return 0;
    }
    if (!isatty(0) && !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
        fprintf(stderr, "no graphical session (set DISPLAY or WAYLAND_DISPLAY), or use --list\n");
        return 1;
    }
    return run_ui();
}
