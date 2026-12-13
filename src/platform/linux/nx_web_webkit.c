// Linux web applet front end (front_web_*): WebKitGTK in its own GtkWindow, the counterpart of web_apple.m.
// WebKitGTK 6.0 + GTK 4 are loaded at run time (dlopen, as SDL3 is): without them, or without a display,
// front_web_open answers -1 and hle_web.c's stand-in takes over. The page comes from the HtmlDocument folder
// through the dmweb:// scheme, the injected window.nx shim is web_apple.m's (nx_web_shim.h), controller state
// reaches it as __dm.pad() calls at the pump's cadence, and content messages arrive on the "dm" script
// message handler. The window is a separate top-level window rather than composited over the game picture
// (Wayland has no cross-toolkit embedding); it opens at the Switch's 1280x720. front_web_shot has no snapshot
// API to build on in WebKitGTK 6.0 and is a logged no-op. GTK runs on the front end's main thread: guest
// threads enqueue requests, nx_web_pump (called from front_run's loop) runs them and iterates the GLib
// main context.
#include "front.h"
#include "nx_web_shim.h"
#include "dm_input.h"
#pragma weak dm_input_peek   // core (hle_hid.c) provides it in the app; platform-only tests link without it
#include "platform/linux/nx_platform.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct _GtkWidget GtkWidget;
typedef struct _GtkWindow GtkWindow;
typedef struct _WebKitWebView WebKitWebView;
typedef struct _WebKitUserContentManager WebKitUserContentManager;
typedef struct _WebKitURIRequest WebKitURIRequest;
typedef struct _WebKitURISchemeRequest WebKitURISchemeRequest;
typedef struct _WebKitURISchemeResponse WebKitURISchemeResponse;
typedef struct _WebKitNavigationAction WebKitNavigationAction;
typedef struct _WebKitPolicyDecision WebKitPolicyDecision;
typedef struct _JSCValue JSCValue;
typedef struct _GInputStream GInputStream;
typedef struct _GBytes GBytes;
typedef struct _GObject GObject;
typedef struct _GCancellable GCancellable;

enum { GTK_WINDOW_TOPLEVEL = 0 };
enum { WEBKIT_LOAD_FINISHED = 3 };
enum { WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION = 0 };

static void *g_gtk, *g_wk, *g_jsc, *g_gobj, *g_gio, *g_glib;
static int g_web_tried, g_web_ok;
static _Atomic int g_web_available;

static int (*p_gtk_init_check)(void);
static GtkWindow *(*p_gtk_window_new)(void);
static void (*p_gtk_window_set_title)(GtkWindow *, const char *);
static void (*p_gtk_window_set_default_size)(GtkWindow *, int, int);
static void (*p_gtk_window_set_child)(GtkWindow *, GtkWidget *);
static void (*p_gtk_widget_show)(GtkWidget *);
static void (*p_gtk_widget_hide)(GtkWidget *);
static void (*p_gtk_window_destroy)(GtkWindow *);
static unsigned long (*p_g_signal_connect_data)(void *, const char *, void *, void *, void *, int);
static int (*p_g_main_context_iteration)(void *, int);
static void *(*p_g_memory_input_stream_new_from_bytes)(GBytes *);
static GBytes *(*p_g_bytes_new)(const void *, size_t);
static void (*p_g_bytes_unref)(GBytes *);
static void (*p_g_object_unref)(void *);
static uint32_t (*p_g_quark_from_static_string)(const char *);
static void *(*p_g_error_new_literal)(uint32_t, int, const char *);
static void (*p_g_error_free)(void *);

static WebKitWebView *(*p_webkit_web_view_new)(void);
static void (*p_webkit_web_view_load_uri)(WebKitWebView *, const char *);
static void (*p_webkit_web_view_evaluate_javascript)(WebKitWebView *, const char *, int64_t, const char *, const char *, GCancellable *, void *, void *);
static int (*p_webkit_web_view_can_go_back)(WebKitWebView *);
static void (*p_webkit_web_view_go_back)(WebKitWebView *);
static void (*p_webkit_web_view_stop_loading)(WebKitWebView *);
static int (*p_webkit_web_view_is_loading)(WebKitWebView *);
static const char *(*p_webkit_web_view_get_uri)(WebKitWebView *);
static WebKitUserContentManager *(*p_webkit_web_view_get_user_content_manager)(WebKitWebView *);
static void *(*p_webkit_settings_get_default)(void);
static void (*p_webkit_settings_set_enable_developer_extras)(void *, int);
static void *(*p_webkit_web_view_get_settings)(WebKitWebView *);
static void (*p_webkit_user_content_manager_add_script)(WebKitUserContentManager *, void *);
static void *(*p_webkit_user_script_new)(const char *, int, int, const char **, const char **);
static void (*p_webkit_user_script_unref)(void *);
static void (*p_webkit_user_content_manager_register_script_message_handler)(WebKitUserContentManager *, const char *, const char *);
static void *(*p_webkit_web_context_get_default)(void);
static void (*p_webkit_web_context_register_uri_scheme)(void *, const char *, void *, void *, void *);
static const char *(*p_webkit_uri_scheme_request_get_path)(WebKitURISchemeRequest *);
static const char *(*p_webkit_uri_scheme_request_get_uri)(WebKitURISchemeRequest *);
static void (*p_webkit_uri_scheme_request_finish_error)(WebKitURISchemeRequest *, void *);
static WebKitURISchemeResponse *(*p_webkit_uri_scheme_response_new)(GInputStream *, int64_t);
static void (*p_webkit_uri_scheme_response_set_content_type)(WebKitURISchemeResponse *, const char *);
static void (*p_webkit_uri_scheme_response_set_status)(WebKitURISchemeResponse *, uint32_t, const char *);
static void (*p_webkit_uri_scheme_request_finish_with_response)(WebKitURISchemeRequest *, WebKitURISchemeResponse *);
static WebKitNavigationAction *(*p_webkit_navigation_policy_decision_get_navigation_action)(WebKitPolicyDecision *);
static WebKitURIRequest *(*p_webkit_navigation_action_get_request)(WebKitNavigationAction *);
static const char *(*p_webkit_uri_request_get_uri)(WebKitURIRequest *);
static void (*p_webkit_policy_decision_use)(WebKitPolicyDecision *);
static void (*p_webkit_policy_decision_ignore)(WebKitPolicyDecision *);
static JSCValue *(*p_jsc_value_object_get_property)(JSCValue *, const char *);
static char *(*p_jsc_value_to_string)(JSCValue *);
static int (*p_jsc_value_to_int32)(JSCValue *);
static void (*p_g_free)(void *);

#define LOAD(lib, name) do { *(void **)(&p_##name) = dlsym(lib, #name); if (!p_##name) { NX_LOGE("web: %s missing", #name); return -1; } } while (0)
static void *open_lib(const char *const *names) {
    for (int i = 0; names[i]; i++) {
        void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
}
static int web_libs_load(void) {
    static const char *gtk_names[] = { "libgtk-4.so.1", "libgtk-4.so", NULL };
    static const char *wk_names[] = { "libwebkitgtk-6.0.so.4", "libwebkitgtk-6.0.so", NULL };
    static const char *jsc_names[] = { "libjavascriptcoregtk-6.0.so.1", "libjavascriptcoregtk-6.0.so", NULL };
    static const char *gobj_names[] = { "libgobject-2.0.so.0", "libgobject-2.0.so", NULL };
    static const char *gio_names[] = { "libgio-2.0.so.0", "libgio-2.0.so", NULL };
    static const char *glib_names[] = { "libglib-2.0.so.0", "libglib-2.0.so", NULL };
    g_gtk = open_lib(gtk_names);
    g_wk = open_lib(wk_names);
    g_jsc = open_lib(jsc_names);
    g_gobj = open_lib(gobj_names);
    g_gio = open_lib(gio_names);
    g_glib = open_lib(glib_names);
    if (!g_gtk || !g_wk || !g_jsc || !g_gobj || !g_gio || !g_glib) return -1;
    LOAD(g_gtk, gtk_init_check);
    LOAD(g_gtk, gtk_window_new);
    LOAD(g_gtk, gtk_window_set_title);
    LOAD(g_gtk, gtk_window_set_default_size);
    LOAD(g_gtk, gtk_window_set_child);
    LOAD(g_gtk, gtk_widget_show);
    LOAD(g_gtk, gtk_widget_hide);
    LOAD(g_gtk, gtk_window_destroy);
    LOAD(g_gobj, g_object_unref);
    LOAD(g_gobj, g_signal_connect_data);
    LOAD(g_glib, g_main_context_iteration);
    LOAD(g_glib, g_free);
    LOAD(g_glib, g_quark_from_static_string);
    LOAD(g_glib, g_error_new_literal);
    LOAD(g_glib, g_error_free);
    LOAD(g_gio, g_memory_input_stream_new_from_bytes);
    LOAD(g_gio, g_bytes_new);
    LOAD(g_gio, g_bytes_unref);
    LOAD(g_wk, webkit_web_view_new);
    LOAD(g_wk, webkit_web_view_load_uri);
    LOAD(g_wk, webkit_web_view_evaluate_javascript);
    LOAD(g_wk, webkit_web_view_can_go_back);
    LOAD(g_wk, webkit_web_view_go_back);
    LOAD(g_wk, webkit_web_view_stop_loading);
    LOAD(g_wk, webkit_web_view_is_loading);
    LOAD(g_wk, webkit_web_view_get_uri);
    LOAD(g_wk, webkit_web_view_get_user_content_manager);
    LOAD(g_wk, webkit_web_view_get_settings);
    LOAD(g_wk, webkit_settings_set_enable_developer_extras);
    LOAD(g_wk, webkit_user_content_manager_add_script);
    LOAD(g_wk, webkit_user_script_new);
    *(void **)(&p_webkit_user_script_unref) = dlsym(g_wk, "webkit_user_script_unref");
    LOAD(g_wk, webkit_web_context_get_default);
    LOAD(g_wk, webkit_web_context_register_uri_scheme);
    LOAD(g_wk, webkit_uri_scheme_request_get_path);
    LOAD(g_wk, webkit_uri_scheme_request_get_uri);
    LOAD(g_wk, webkit_uri_scheme_request_finish_error);
    LOAD(g_wk, webkit_uri_scheme_response_new);
    LOAD(g_wk, webkit_uri_scheme_response_set_content_type);
    LOAD(g_wk, webkit_uri_scheme_response_set_status);
    LOAD(g_wk, webkit_uri_scheme_request_finish_with_response);
    LOAD(g_wk, webkit_navigation_policy_decision_get_navigation_action);
    LOAD(g_wk, webkit_navigation_action_get_request);
    LOAD(g_wk, webkit_uri_request_get_uri);
    LOAD(g_wk, webkit_policy_decision_use);
    LOAD(g_wk, webkit_policy_decision_ignore);
    LOAD(g_jsc, jsc_value_object_get_property);
    LOAD(g_jsc, jsc_value_to_string);
    LOAD(g_jsc, jsc_value_to_int32);
    return 0;
}
#undef LOAD

// Called once from the front end's main thread (front_run) before the guest starts.
int nx_web_prepare(void) {
    if (g_web_tried) return g_web_ok ? 0 : -1;
    g_web_tried = 1;
    if (web_libs_load() != 0) { NX_LOGW("web applet: WebKitGTK/GTK libraries not loaded"); return -1; }
    if (!p_gtk_init_check()) { NX_LOGW("web applet: GTK cannot open a display"); return -1; }
    g_web_ok = 1;
    atomic_store(&g_web_available, 1);
    return 0;
}
int nx_web_available(void) { return atomic_load(&g_web_available); }

// ---------------------------------------------------------------- request queue (guest thread -> pump)
enum web_op { WEB_OP_OPEN, WEB_OP_SHOW, WEB_OP_SEND, WEB_OP_CLOSE };
typedef struct web_req {
    struct web_req *next;
    int op;
    char dir[512], path[1024], callback[256], msg[1024];
    size_t msg_len;
    int hidden;
    dm_web_opts opts;
    int done;
} web_req;
static pthread_mutex_t g_req_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_req_cv = PTHREAD_COND_INITIALIZER;
static web_req *g_req_head, *g_req_tail;
static void web_enqueue(web_req *r) {
    pthread_mutex_lock(&g_req_mu);
    r->next = NULL;
    if (g_req_tail) g_req_tail->next = r;
    else g_req_head = r;
    g_req_tail = r;
    pthread_cond_broadcast(&g_req_cv);
    pthread_mutex_unlock(&g_req_mu);
}

// ---------------------------------------------------------------- pump-side state (main thread only)
static GtkWindow *g_win;
static WebKitWebView *g_view;
static char g_dir[512], g_callback[256], g_top[128];
static int g_shown, g_loaded, g_closed;
static char *g_pending[64];
static int g_npending;
static uint64_t g_mask, g_last_b;
static int32_t g_last_ax[4];
static int g_logged_shot;

static void web_page_message(const char *js);
void nx_web_deliver(const char *m);
static char g_doc_uri[1400];
static int64_t g_load_started;
static const char *web_mime(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    ext++;
    struct { const char *ext, *mime; } tab[] = {
        { "html", "text/html" }, { "htm", "text/html" }, { "css", "text/css" }, { "js", "text/javascript" },
        { "json", "application/json" }, { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
        { "gif", "image/gif" }, { "webp", "image/webp" }, { "svg", "image/svg+xml" }, { "wav", "audio/wav" },
        { "mp3", "audio/mpeg" }, { "ogg", "audio/ogg" }, { "m4a", "audio/mp4" }, { "mp4", "video/mp4" },
        { "webm", "video/webm" }, { "woff", "font/woff" }, { "woff2", "font/woff2" }, { "ttf", "font/ttf" },
        { "otf", "font/otf" }, { "txt", "text/plain" }, { "xml", "application/xml" },
    };
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) if (!strcmp(ext, tab[i].ext)) return tab[i].mime;
    return "application/octet-stream";
}
static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) n = 0;
    uint8_t *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    *len = fread(buf, 1, (size_t)n, f);
    fclose(f);
    return buf;
}
// The document's files through dmweb:// (web_apple.m serve): the request path is "<rel>" under the document
// folder; a relative URL that climbs out is looked up inside the document's first folder (top).
static void scheme_finish_empty(WebKitURISchemeRequest *req, uint32_t status) {
    GBytes *empty = p_g_bytes_new("", 0);
    GInputStream *stream = p_g_memory_input_stream_new_from_bytes(empty);
    WebKitURISchemeResponse *resp = p_webkit_uri_scheme_response_new(stream, 0);
    p_webkit_uri_scheme_response_set_status(resp, status, status == 404 ? "Not Found" : "OK");
    p_webkit_uri_scheme_response_set_content_type(resp, "text/plain");
    p_webkit_uri_scheme_request_finish_with_response(req, resp);
    p_g_object_unref(stream);
    p_g_object_unref(resp);
    p_g_bytes_unref(empty);
}
static void scheme_cb(WebKitURISchemeRequest *req, void *user_data) {
    (void)user_data;
    const char *uri = p_webkit_uri_scheme_request_get_uri(req);
    if (uri && !strncmp(uri, "dmweb://msg/", 12)) {   // the shim's post(): one JSON message, URL-encoded
        char enc[4096];
        const char *e = uri + 12;
        size_t k = 0;
        while (*e && k + 1 < sizeof enc) {
            if (*e == '%' && e[1] && e[2]) {
                int hi = (e[1] >= '0' && e[1] <= '9') ? e[1] - '0' : (e[1] >= 'a' && e[1] <= 'f') ? e[1] - 'a' + 10 : e[1] - 'A' + 10;
                int lo = (e[2] >= '0' && e[2] <= '9') ? e[2] - '0' : (e[2] >= 'a' && e[2] <= 'f') ? e[2] - 'a' + 10 : e[2] - 'A' + 10;
                enc[k++] = (char)(hi * 16 + lo);
                e += 3;
            } else if (*e == '+') { enc[k++] = ' '; e++; }
            else enc[k++] = *e++;
        }
        enc[k] = 0;
        web_page_message(enc);
        scheme_finish_empty(req, 200);
        return;
    }
    const char *path = p_webkit_uri_scheme_request_get_path(req);
    char rel[1024];
    snprintf(rel, sizeof rel, "%s", path ? path : "");
    while (rel[0] == '/') memmove(rel, rel + 1, strlen(rel));
    uint8_t *data = NULL;
    size_t len = 0;
    char full[1400];
    if (!strcmp(rel, "__dm_font/nintendo_ext.ttf")) {
        const char *e = getenv("DM_SHARED_FONT_EXT"), *fd = getenv("DM_FONT_DIR");
        char fontpath[1024] = "";
        if (e) snprintf(fontpath, sizeof fontpath, "%s", e);
        else if (fd) snprintf(fontpath, sizeof fontpath, "%s/nintendo_ext.ttf", fd);
        if (fontpath[0]) data = read_file(fontpath, &len);
    } else if (rel[0] && !strstr(rel, "..")) {
        snprintf(full, sizeof full, "%s/%s", g_dir, rel);
        data = read_file(full, &len);
        if (!data && g_top[0] && strncmp(rel, g_top, strlen(g_top))) {
            snprintf(full, sizeof full, "%s/%s/%s", g_dir, g_top, rel);
            data = read_file(full, &len);
            if (data) {
                static int n;
                if (n++ < 4) NX_LOGW("web: %s found in the document's folder as %s/%s", uri, g_top, rel);
            }
        }
    }
    if (!data) {
        NX_LOGW("[RED] web: the page asked for %s, which its document does not have", uri);
        if (uri && g_doc_uri[0] && !strcmp(uri, g_doc_uri)) {
            void *err = p_g_error_new_literal(p_g_quark_from_static_string("g-io-error-quark"), 1 /* G_IO_ERROR_NOT_FOUND */, "document not found");
            p_webkit_uri_scheme_request_finish_error(req, err);
            p_g_error_free(err);
        } else scheme_finish_empty(req, 404);
        return;
    }
    GBytes *bytes = p_g_bytes_new(data, len);
    GInputStream *stream = p_g_memory_input_stream_new_from_bytes(bytes);
    WebKitURISchemeResponse *resp = p_webkit_uri_scheme_response_new(stream, (int64_t)len);
    p_webkit_uri_scheme_response_set_content_type(resp, web_mime(rel));
    p_webkit_uri_scheme_request_finish_with_response(req, resp);
    p_g_object_unref(stream);
    p_g_object_unref(resp);
    p_g_bytes_unref(bytes);
    free(data);
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void web_end(uint32_t reason, const char *url) {
    if (g_closed) return;
    g_closed = 1;
    g_shown = 0;
    if (g_win) p_gtk_widget_hide((GtkWidget *)g_win);
    dm_web_ended(reason, url);
}
static void web_failed(const char *why) {
    if (g_loaded || g_closed) return;
    dm_web_failed(why);
}
// The page's messages arrive as XHRs to dmweb://msg/<url-encoded JSON> (the shim's post transport):
// {"k":"msg","d":"..."} content, {"k":"end","r":N} endApplet/close, {"k":"back"} the footer's B,
// {"k":"log","d":"..."} console. Minimal reader for exactly those shapes (our own shim's output).
static int json_str_field(const char *js, const char *key, char *out, size_t n) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(js, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t k = 0;
    while (*p && *p != '"' && k + 1 < n) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[k++] = '\n';
            else if (*p == 't') out[k++] = '\t';
            else if (*p == 'r') out[k++] = '\r';
            else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
                unsigned v = 0;
                for (int i = 1; i <= 4; i++) { char c = p[i]; v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10); }
                p += 4;
                if (v < 0x80) out[k++] = (char)v;
                else if (v < 0x800) { if (k + 2 >= n) break; out[k++] = (char)(0xc0 | (v >> 6)); out[k++] = (char)(0x80 | (v & 0x3f)); }
                else { if (k + 3 >= n) break; out[k++] = (char)(0xe0 | (v >> 12)); out[k++] = (char)(0x80 | ((v >> 6) & 0x3f)); out[k++] = (char)(0x80 | (v & 0x3f)); }
            } else out[k++] = *p;
            p++;
        } else out[k++] = *p++;
    }
    out[k] = 0;
    return *p == '"';
}
static void web_page_message(const char *js) {
    if (g_closed || !js) return;
    char k[32];
    if (!json_str_field(js, "k", k, sizeof k)) return;
    if (!strcmp(k, "msg")) {
        char d[1024];
        if (json_str_field(js, "d", d, sizeof d)) dm_web_message(d, strlen(d));
    } else if (!strcmp(k, "back")) {
        if (g_view && p_webkit_web_view_can_go_back(g_view)) p_webkit_web_view_go_back(g_view);
        else web_end(1, NULL);
    } else if (!strcmp(k, "end")) {
        const char *r = strstr(js, "\"r\":");
        web_end(r ? (uint32_t)atoi(r + 4) : 0, NULL);
    } else if (!strcmp(k, "log")) {
        char d[512];
        static int n;
        if (json_str_field(js, "d", d, sizeof d) && n++ < 200) NX_LOGI("web: page %s", d);
    }
}
// Load state by polling (no GObject signals in this front end; see the file header): finished flushes
// pending content messages; the callback URL ends the page (exit reason 3, the URL as the last URL);
// a load that never finishes within 10 s, or whose main document the scheme handler refused, failed.
static void web_poll_load(void) {
    if (!g_view || g_closed) return;
    const char *uri = p_webkit_web_view_get_uri(g_view);
    if (uri && g_callback[0] && !strncmp(uri, g_callback, strlen(g_callback))) { web_end(3, uri); return; }
    if (g_loaded) return;
    if (!p_webkit_web_view_is_loading(g_view)) {
        if (uri && !strcmp(uri, g_doc_uri)) {
            g_loaded = 1;
            for (int i = 0; i < g_npending; i++) { nx_web_deliver(g_pending[i]); free(g_pending[i]); }
            g_npending = 0;
        } else if (g_load_started && now_ms() - g_load_started > 10000) {
            web_failed("load timed out");
        }
    }
}

void nx_web_deliver(const char *m) {
    if (!g_view) return;
    // JSON string literal for the message (escape for JS string context)
    size_t cap = strlen(m) * 6 + 64;
    char *js = malloc(cap);
    if (!js) return;
    int n = snprintf(js, cap, "window.__dm&&__dm.recv(\"");
    for (const char *p = m; *p && n < (int)cap - 8; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') n += snprintf(js + n, cap - (size_t)n, "\\%c", c);
        else if (c == '\n') n += snprintf(js + n, cap - (size_t)n, "\\n");
        else if (c == '\r') n += snprintf(js + n, cap - (size_t)n, "\\r");
        else if (c == '\t') n += snprintf(js + n, cap - (size_t)n, "\\t");
        else if (c < 0x20) n += snprintf(js + n, cap - (size_t)n, "\\u%04x", c);
        else js[n++] = (char)c;
    }
    snprintf(js + n, cap - (size_t)n, "\")");
    p_webkit_web_view_evaluate_javascript(g_view, js, -1, NULL, NULL, NULL, NULL, NULL);
    free(js);
}
static void web_eval(const char *js) {
    if (g_view) p_webkit_web_view_evaluate_javascript(g_view, js, -1, NULL, NULL, NULL, NULL, NULL);
}
static void web_send_now(const char *m) {
    if (g_loaded) nx_web_deliver(m);
    else if (g_npending < 64) g_pending[g_npending++] = strdup(m);
}
static void web_poll_input(void) {
    if (!g_shown || g_closed || !g_view || !dm_input_peek) return;
    uint64_t b;
    int32_t a[4];
    dm_input_peek(&b, a);
    g_mask &= b;
    b &= ~g_mask;
    for (int i = 0; i < 4; i++) if (abs(a[i]) < DM_STICK_MAX / 8) a[i] = 0;
    if (b == g_last_b && !memcmp(a, g_last_ax, sizeof a)) return;
    g_last_b = b;
    memcpy(g_last_ax, a, sizeof a);
    char js[128];
    snprintf(js, sizeof js, "window.__dm&&__dm.pad(%llu,%d,%d,%d,%d)",
             (unsigned long long)b, a[0], a[1], a[2], a[3]);
    web_eval(js);
}
static void web_start_input(void) {
    uint64_t b = 0;
    int32_t a[4] = {0, 0, 0, 0};
    if (dm_input_peek) dm_input_peek(&b, a);
    g_mask = b;   // held as the page appears: left out until released (upstream mask)
    g_last_b = 0;
    memset(g_last_ax, 0, sizeof g_last_ax);
    web_eval("window.__dm&&__dm.show()");
}
static void web_close_now(void) {
    g_closed = 1;
    g_shown = 0;
    g_loaded = 0;
    for (int i = 0; i < g_npending; i++) free(g_pending[i]);
    g_npending = 0;
    if (g_view) { p_webkit_web_view_stop_loading(g_view); g_view = NULL; }
    if (g_win) { p_gtk_window_destroy(g_win); g_win = NULL; }
}
static int g_scheme_registered;
static int on_win_close_request(GtkWindow *win, void *ud) {
    (void)win; (void)ud;
    g_view = NULL;
    g_win = NULL;
    web_end(1, NULL);
    return 0;   // allow GTK to destroy the window
}
static void web_open_now(web_req *r) {
    web_close_now();
    g_closed = 0;
    g_shown = 0;
    g_loaded = 0;
    g_npending = 0;
    snprintf(g_dir, sizeof g_dir, "%s", r->dir);
    snprintf(g_callback, sizeof g_callback, "%s", r->callback);
    g_top[0] = 0;
    {
        const char *slash = strchr(r->path, '/');
        if (slash && slash != r->path) snprintf(g_top, sizeof g_top, "%.*s", (int)(slash - r->path), r->path);
    }
    if (!g_scheme_registered) {
        void *ctx = p_webkit_web_context_get_default();
        p_webkit_web_context_register_uri_scheme(ctx, "dmweb", (void *)scheme_cb, NULL, NULL);
        g_scheme_registered = 1;
    }
    g_view = p_webkit_web_view_new();
    if (!g_view) return;
    void *settings = p_webkit_web_view_get_settings(g_view);
    (void)settings;
    WebKitUserContentManager *ucm = p_webkit_web_view_get_user_content_manager(g_view);
    {
        const char *ae = getenv("DM_AUDIO");
        int sound = (ae ? atoi(ae) != 0 : 0);
        const char *dbg = getenv("DM_WEB_LOG");
        char cfg[256];
        snprintf(cfg, sizeof cfg, "window.__dm_cfg={muted:%s,repeat_delay:%u,repeat_pulse:%u,debug:%s};",
                 sound ? "false" : "true", r->opts.repeat_delay, r->opts.repeat_pulse, dbg && atoi(dbg) ? "true" : "false");
        size_t slen = strlen(cfg) + strlen(k_web_shim) + 1;
        char *script = malloc(slen);
        if (script) {
            snprintf(script, slen, "%s%s", cfg, k_web_shim);
            void *user_script = p_webkit_user_script_new(script, 0 /* AT_DOCUMENT_START */, 0 /* INJECT_FRAMES_ALL */, NULL, NULL);
            if (user_script) {
                p_webkit_user_content_manager_add_script(ucm, user_script);
                if (p_webkit_user_script_unref) p_webkit_user_script_unref(user_script);
            }
            free(script);
        }
    }
    g_win = p_gtk_window_new();
    p_g_signal_connect_data(g_win, "close-request", (void *)on_win_close_request, NULL, NULL, 0);
    p_gtk_window_set_title(g_win, "nxnative — web applet");
    p_gtk_window_set_default_size(g_win, 1280, 720);
    p_gtk_window_set_child(g_win, (GtkWidget *)g_view);
    char uri[1400];
    // percent-encode minimal set for the path+query (spaces, #, ")
    const char *pp = r->path;
    char *o = uri;
    snprintf(uri, sizeof uri, "dmweb://doc/");
    o = uri + strlen(uri);
    for (; *pp && o < uri + sizeof uri - 4; pp++) {
        unsigned char c = (unsigned char)*pp;
        if (c == ' ' || c == '#' || c == '"' || c == '<' || c == '>') o += sprintf(o, "%%%02X", c);
        else *o++ = (char)c;
    }
    *o = 0;
    snprintf(g_doc_uri, sizeof g_doc_uri, "%s", uri);
    g_load_started = now_ms();
    p_webkit_web_view_load_uri(g_view, uri);
    if (!r->hidden) {
        g_shown = 1;
        p_gtk_widget_show((GtkWidget *)g_win);
        web_start_input();
    }
}
static void web_show_now(void) {
    if (!g_win || g_closed || g_shown) return;
    g_shown = 1;
    p_gtk_widget_show((GtkWidget *)g_win);
    web_start_input();
}

// Web applet seam (front.h): called from guest threads; the work happens in nx_web_pump on the front thread.
int front_web_open(const char *dir, const char *path, const char *callback, int hidden, const dm_web_opts *opts) {
    if (!nx_web_available()) return -1;   // no window or no WebKitGTK: the caller's stand-in answers
    web_req *r = calloc(1, sizeof *r);
    if (!r) return -1;
    r->op = WEB_OP_OPEN;
    snprintf(r->dir, sizeof r->dir, "%s", dir ? dir : "");
    snprintf(r->path, sizeof r->path, "%s", path ? path : "");
    snprintf(r->callback, sizeof r->callback, "%s", callback ? callback : "");
    r->hidden = !!hidden;
    if (opts) r->opts = *opts;
    web_enqueue(r);
    return 0;
}
void front_web_show(void) {
    if (!nx_web_available()) return;
    web_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->op = WEB_OP_SHOW;
    web_enqueue(r);
}
void front_web_send(const char *msg, size_t n) {
    if (!nx_web_available()) return;
    web_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->op = WEB_OP_SEND;
    size_t take = n < sizeof r->msg - 1 ? n : sizeof r->msg - 1;
    if (msg && take) memcpy(r->msg, msg, take);
    r->msg[take] = 0;
    r->msg_len = take;
    web_enqueue(r);
}
void front_web_close(void) {
    if (!nx_web_available()) return;
    web_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->op = WEB_OP_CLOSE;
    web_enqueue(r);
}
void front_web_shot(const char *path) {
    (void)path;
    static int logged;
    if (!logged++) NX_LOGW("web: page screenshots are not available (WebKitGTK 6.0 has no snapshot API)");
}

// Pump: run queued requests and iterate the GLib main context (front_run calls this each loop turn).
void nx_web_pump(void) {
    if (!g_web_ok) return;
    for (;;) {
        pthread_mutex_lock(&g_req_mu);
        web_req *r = g_req_head;
        if (r) {
            g_req_head = r->next;
            if (!g_req_head) g_req_tail = NULL;
        }
        pthread_mutex_unlock(&g_req_mu);
        if (!r) break;
        switch (r->op) {
            case WEB_OP_OPEN: web_open_now(r); break;
            case WEB_OP_SHOW: web_show_now(); break;
            case WEB_OP_SEND: web_send_now(r->msg); break;
            case WEB_OP_CLOSE: web_close_now(); break;
        }
        free(r);
    }
    web_poll_input();
    web_poll_load();
    for (int i = 0; i < 8; i++)
        if (!p_g_main_context_iteration(NULL, 0)) break;
}
