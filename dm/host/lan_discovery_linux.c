// Local LAN peers for DM_NETWORK=lan on Linux: HTTP service discovery (mDNS via Avahi, loaded at runtime),
// plus DM_LAN_PEERS (dm_lan_peers.h). This is the Linux counterpart of lan_discovery.m: the same wire protocol and
// admission rules, the same logs, the same hooks table. Differences forced by the platform:
// - No Local Network Access permission model and no NWPath: interfaces come from getifaddrs, Wi-Fi is told from wired
//   by sysfs (/sys/class/net/<if>/wireless or phy80211), interface changes arrive over a NETLINK_ROUTE socket.
// - Discovery prefers the first wireless interface; on a machine with none (a wired Asahi desktop) the first wired
//   interface is used instead of waiting forever for Wi-Fi (the log line then ends "wired").
// - Bonjour's DNSServiceReconfirmRecord has no Avahi equivalent: reconnecting the browser (reconfirm_svc) is the
//   substitute that makes the daemon re-query and flush a vanished service.
// - libavahi-client/libavahi-common are dlopen'd (only the runtime libraries are assumed, no -devel package):
//   without them, or without avahi-daemon, discovery stays off and typed DM_LAN_PEERS still work.
// Session state is touched only on the worker thread (the serial-queue rule of lan_discovery.m); the socket path
// reads the route snapshot and the cached roster under their mutexes.
#include "dm_lan_peers.h"
#if __has_include("game_profile.h")
#include "game_profile.h"   // the game host has a profile (DM_GAME_ID); a bare launcher process does not
#include "hle.h"            // dm_control_read: the game's control data
#endif
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#ifndef RTMGRP_LINK
#define RTMGRP_LINK 1
#endif
#ifndef RTMGRP_IPV4_IFADDR
#define RTMGRP_IPV4_IFADDR 0x10
#endif
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <strings.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum {
    LAN_IF_MAX = 8,
    LAN_LOCAL_MAX = 32,
    LAN_SVC_MAX = 2 * DM_LAN_PEER_CAP,   // matching services tracked at once: a full roster, and as many failing or stale
    LAN_OUT_MAX = 4,                     // validations in flight
    LAN_IN_MAX = 8,                      // requests served at once; more are refused
    LAN_REQ_MAX = 2048,                  // request head read by the server
    LAN_RESP_MAX = 4096,                 // response read by the client
    LAN_IO_MS = 3000,                    // one validation, resolve to answer; also how long a replay of the browse runs
    LAN_RETRY_MS = 5000,                 // a failed validation waits this long times its failures in a row (at most 6)
    LAN_RECHECK_MS = 15000,              // a validated peer is asked again after this long; replays are this far apart
    LAN_FAILS = 2,                       // rechecks in a row that fail before a validated peer leaves the roster
    LAN_LCID_MAX = 8,                    // nn::ns::ApplicationControlProperty's u64 LocalCommunicationId[8]
    LAN_NACP_LCID = 0x30b0,              // ... at this offset of control.nacp
};

typedef struct { uint32_t index, addr, mask; int wifi; } lan_if;
typedef struct {
    lan_if ifs[LAN_IF_MAX];
    uint32_t local[LAN_LOCAL_MAX];
    uint32_t wifi_index;   // the discovery interface (first Wi-Fi, else first wired)
    int nif, nlocal;
} lan_routes;

// Avahi client API, loaded at runtime: only the declarations this file uses (avahi-client + avahi-common headers,
// Fedora's libavahi 0.9; the enums are AVAHI_SERVER_* / AVAHI_BROWSER_* / AVAHI_RESOLVER_* from defs.h).
typedef struct AvahiStringList AvahiStringList;
typedef struct AvahiSimplePoll AvahiSimplePoll;
typedef struct AvahiClient AvahiClient;
typedef struct AvahiServiceBrowser AvahiServiceBrowser;
typedef struct AvahiServiceResolver AvahiServiceResolver;
typedef struct AvahiEntryGroup AvahiEntryGroup;
typedef struct { int proto; uint8_t data[16]; } lan_avahi_address;   // AvahiAddress: proto, then the address in network order
enum { LAN_AVAHI_UNSPEC = -1, LAN_AVAHI_INET = 0, LAN_AVAHI_INET6 = 1 };
enum { LAN_AVAHI_CLIENT_RUNNING = 2, LAN_AVAHI_CLIENT_FAILURE = 3 };
enum { LAN_AVAHI_BROWSER_NEW = 0, LAN_AVAHI_BROWSER_REMOVE = 1, LAN_AVAHI_BROWSER_FAILURE = 4 };
enum { LAN_AVAHI_RESOLVER_FOUND = 0, LAN_AVAHI_RESOLVER_FAILURE = 1 };
enum { LAN_AVAHI_GROUP_FAILURE = 4 };
typedef void (*lan_avahi_client_cb)(AvahiClient *, int, void *);
typedef void (*lan_avahi_browser_cb)(AvahiServiceBrowser *, int, int, int, const char *, const char *, const char *, int, void *);
typedef void (*lan_avahi_resolver_cb)(AvahiServiceResolver *, int, int, int, const char *, const char *, const char *, const char *, const lan_avahi_address *, uint16_t, AvahiStringList *, int, void *);
typedef void (*lan_avahi_group_cb)(AvahiEntryGroup *, int, void *);

static struct {
    void *lib;
    AvahiSimplePoll *(*simple_poll_new)(void);
    void (*simple_poll_free)(AvahiSimplePoll *);
    int (*simple_poll_iterate)(AvahiSimplePoll *, int);
    void (*simple_poll_quit)(AvahiSimplePoll *);
    AvahiClient *(*client_new)(const AvahiSimplePoll *, int, lan_avahi_client_cb, void *, int *);
    int (*client_get_state)(AvahiClient *);
    void (*client_free)(AvahiClient *);
    AvahiServiceBrowser *(*service_browser_new)(AvahiClient *, int, int, const char *, const char *, int, lan_avahi_browser_cb, void *);
    int (*service_browser_free)(AvahiServiceBrowser *);
    AvahiServiceResolver *(*service_resolver_new)(AvahiClient *, int, int, const char *, const char *, const char *, int, int, lan_avahi_resolver_cb, void *);
    int (*service_resolver_free)(AvahiServiceResolver *);
    AvahiEntryGroup *(*entry_group_new)(AvahiClient *, lan_avahi_group_cb, void *);
    int (*entry_group_free)(AvahiEntryGroup *);
    int (*entry_group_add_service_strlst)(AvahiEntryGroup *, int, int, int, const char *, const char *, const char *, const char *, uint16_t, AvahiStringList *, ...);
    int (*entry_group_commit)(AvahiEntryGroup *);
    int (*entry_group_reset)(AvahiEntryGroup *);
    AvahiStringList *(*string_list_add_pair)(AvahiStringList *, const char *, const char *);
    AvahiStringList *(*string_list_find)(const AvahiStringList *, const char *);
    const char *(*string_list_get_text)(const AvahiStringList *);
    void (*string_list_free)(AvahiStringList *);
} g_ava;
static int g_ava_loaded = -1;   // -1 unknown, 0 failed, 1 loaded (written once, read anywhere)

static int lan_avahi_load(void) {
    if (g_ava_loaded >= 0) return g_ava_loaded;
    void *lib = dlopen("libavahi-client.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libavahi-client.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { g_ava_loaded = 0; return 0; }
    g_ava.lib = lib;
#define LAN_AVAHI_SYM(field, name) do { *(void **)&g_ava.field = dlsym(lib, name); if (!g_ava.field) { g_ava_loaded = 0; return 0; } } while (0)
    LAN_AVAHI_SYM(simple_poll_new, "avahi_simple_poll_new");
    LAN_AVAHI_SYM(simple_poll_free, "avahi_simple_poll_free");
    LAN_AVAHI_SYM(simple_poll_iterate, "avahi_simple_poll_iterate");
    LAN_AVAHI_SYM(simple_poll_quit, "avahi_simple_poll_quit");
    LAN_AVAHI_SYM(client_new, "avahi_client_new");
    LAN_AVAHI_SYM(client_get_state, "avahi_client_get_state");
    LAN_AVAHI_SYM(client_free, "avahi_client_free");
    LAN_AVAHI_SYM(service_browser_new, "avahi_service_browser_new");
    LAN_AVAHI_SYM(service_browser_free, "avahi_service_browser_free");
    LAN_AVAHI_SYM(service_resolver_new, "avahi_service_resolver_new");
    LAN_AVAHI_SYM(service_resolver_free, "avahi_service_resolver_free");
    LAN_AVAHI_SYM(entry_group_new, "avahi_entry_group_new");
    LAN_AVAHI_SYM(entry_group_free, "avahi_entry_group_free");
    LAN_AVAHI_SYM(entry_group_add_service_strlst, "avahi_entry_group_add_service_strlst");
    LAN_AVAHI_SYM(entry_group_commit, "avahi_entry_group_commit");
    LAN_AVAHI_SYM(entry_group_reset, "avahi_entry_group_reset");
    LAN_AVAHI_SYM(string_list_add_pair, "avahi_string_list_add_pair");
    LAN_AVAHI_SYM(string_list_find, "avahi_string_list_find");
    LAN_AVAHI_SYM(string_list_get_text, "avahi_string_list_get_text");
    LAN_AVAHI_SYM(string_list_free, "avahi_string_list_free");
#undef LAN_AVAHI_SYM
    g_ava_loaded = 1;
    return 1;
}

enum { SVC_IDLE = 0, SVC_RESOLVING, SVC_CONNECTING, SVC_READING };
typedef struct {
    char name[64];      // Bonjour service name, the key; empty when unused
    char id[17];        // TXT nxid, which the resolve and the HTTP answer must repeat
    char title[17];     // TXT nxtitle, which they must repeat too: this game's, or another's that shares a LocalCommunicationId
    uint32_t addr;      // validated address in network order; 0 until the service answered
    uint16_t port;      // resolved port (host order)
    int phase, fails, reconfirmed;
    int64_t due_ms;     // next validation, or the deadline of the one in flight
    AvahiServiceResolver *resolve;
    int fd;             // validation connection, -1 when none
    uint32_t peer_addr; // address being validated, in network order
    char acc[LAN_RESP_MAX + 1];
    size_t acc_len;
} lan_svc;
typedef struct { int fd; char acc[LAN_REQ_MAX]; size_t len; int64_t due; } lan_in;

static _Atomic int g_running;
static pthread_t g_worker;
static int g_worker_started;
static AvahiSimplePoll *g_poll;
static AvahiClient *g_client;
static int g_client_state = -1, g_client_tried;
static int64_t g_client_due;
static int g_nl_fd = -1;
static _Atomic int g_reparse;   // dm_lan_apply_saved_peers asked for an explicit-peers reparse
static char g_instance[64], g_id[24], g_title[24];
static uint64_t g_lcid[LAN_LCID_MAX];           // this game's LocalCommunicationIds, each once
static int g_nlcid;
static char g_lcid_text[LAN_LCID_MAX * 17];     // TXT nxlcid: the same, 16 uppercase hex digits each, comma separated
// The socket path reads this snapshot without dispatching onto the worker for each packet.
static pthread_mutex_t g_route_lock = PTHREAD_MUTEX_INITIALIZER;
static lan_routes g_routes;
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_cached[DM_LAN_PEER_CAP];
static int g_ncached;
// Worker-thread state below.
static uint32_t g_explicit[DM_LAN_PEER_CAP];
static int g_nexplicit;
static char g_explicit_logged[256];        // the last "explicit peers" line, so each change logs once
static int g_explicit_said;
static uint32_t g_wifi_index, g_wifi_addr, g_wifi_mask;
static _Atomic uint64_t g_wifi_config;
static char g_wifi_name[IF_NAMESIZE];
static int g_wifi_is_wifi = 1;
static int g_wifi_said;                    // "no Wi-Fi" logged for the current state
static int g_listen_fd = -1;
static uint16_t g_listen_port;
static AvahiEntryGroup *g_group;
static AvahiServiceBrowser *g_browser, *g_refill;   // the live browse, and a short replay of it (svc_kick)
static int g_http_refused, g_overflow;   // refused: stopped by an authorization failure, until a grant or a new Wi-Fi (kept for parity; Linux has no LNA)
static int g_logged_full, g_logged_fail, g_logged_title;
static int64_t g_http_due, g_refill_due, g_refill_after;
static lan_svc g_svc[LAN_SVC_MAX];
static lan_in g_in[LAN_IN_MAX];

static int lan_wanted(void) {
    const char *v = getenv("DM_NETWORK");
    return v && !strcmp(v, "lan");
}
static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static const char *ip_text(uint32_t addr_be, char *buf) {
    struct in_addr a = { addr_be };
    return inet_ntop(AF_INET, &a, buf, INET_ADDRSTRLEN) ? buf : "?";
}
static int prefix_of(uint32_t mask_be) { return __builtin_popcount(mask_be); }

// The directly attached interface for a unicast address: the discovery Wi-Fi first, then another Wi-Fi, then the wired
// subnet with the longest prefix. 0 for this device's own addresses, loopback, multicast, and a subnet's network or
// broadcast address. Caller holds g_route_lock or is on the worker thread (the only writer).
static unsigned route_for(uint32_t addr) {
    unsigned octet = ntohl(addr) >> 24;
    if (!octet || octet == 127 || octet >= 224) return 0;
    for (int i = 0; i < g_routes.nlocal; i++) if (addr == g_routes.local[i]) return 0;
    const lan_if *best = NULL;
    for (int i = 0; i < g_routes.nif; i++) {
        const lan_if *iface = &g_routes.ifs[i];
        uint32_t net = iface->addr & iface->mask;
        if ((addr & iface->mask) != net) continue;
        if (ntohl(~iface->mask) > 1 && (addr == net || addr == (net | ~iface->mask))) return 0;
        if (!best || (iface->wifi && !best->wifi) ||
            (iface->wifi == best->wifi && best->index != g_routes.wifi_index &&
             prefix_of(iface->mask) > prefix_of(best->mask))) best = iface;
    }
    return best ? best->index : 0;
}
static int on_wifi(uint32_t addr) {
    return g_wifi_index && (addr & g_wifi_mask) == (g_wifi_addr & g_wifi_mask) && route_for(addr) == g_wifi_index;
}

unsigned dm_lan_peer_interface(uint32_t addr) {
    if (!lan_wanted()) return 0;
    pthread_mutex_lock(&g_route_lock);
    unsigned index = route_for(addr);
    pthread_mutex_unlock(&g_route_lock);
    return index;
}

static void republish(void) {
    pthread_mutex_lock(&g_cache_lock);
    g_ncached = 0;
    for (int i = 0; i < g_nexplicit + LAN_SVC_MAX && g_ncached < DM_LAN_PEER_CAP; i++) {
        uint32_t addr = i < g_nexplicit ? g_explicit[i] : g_svc[i - g_nexplicit].addr;
        int seen = !addr;
        for (int j = 0; j < g_ncached && !seen; j++) seen = g_cached[j] == addr;
        if (!seen) g_cached[g_ncached++] = addr;
    }
    pthread_mutex_unlock(&g_cache_lock);
}

// The LocalCommunicationIds of the game's control data that name a network, each once, in their order: not 0 (an unused
// entry) and not -1 (AutoLocalCommunicationId, which stands for the first entry).
static void lcid_set(const uint64_t *ids, int n) {
    g_nlcid = 0;
    g_lcid_text[0] = 0;
    for (int i = 0; i < n && g_nlcid < LAN_LCID_MAX; i++) {
        int seen = !ids[i] || ids[i] == UINT64_MAX;
        for (int j = 0; j < g_nlcid && !seen; j++) seen = g_lcid[j] == ids[i];
        if (seen) continue;
        size_t len = strlen(g_lcid_text);
        snprintf(g_lcid_text + len, sizeof g_lcid_text - len, "%s%016llX", g_nlcid ? "," : "", (unsigned long long)ids[i]);
        g_lcid[g_nlcid++] = ids[i];
    }
}

static uint32_t lan_random32(void) {
    uint32_t v = 0;
    if (getrandom(&v, sizeof v, 0) == (ssize_t)sizeof v) return v;
    return (uint32_t)(now_ms() ^ (getpid() << 16) ^ rand());
}

// The instance name and TXT: a random ID for this process, the title ID the host was built for (DM_GAME_ID, the
// base game's, which the app's DMTitleID repeats; a bare dmhost on Linux has no bundle), and the LocalCommunicationIds
// this game's nn::ldn can use: those of its control data, the first, which AutoLocalCommunicationId stands for, replaced
// by the program ID when it is 0 or there is no control data, as hle_ldn.c resolves it. Peers of another protocol
// version are not this room, nor those of another game unless the two share a LocalCommunicationId (lcid_shared). The
// Linux launcher has no profile: it only asks for access.
static void ensure_instance(void) {
    if (g_instance[0]) return;
    snprintf(g_id, sizeof g_id, "%08x%08x", lan_random32(), lan_random32());
    snprintf(g_instance, sizeof g_instance, "nxnative-%s", g_id);
    uint64_t ids[LAN_LCID_MAX] = { 0 };
#ifdef DM_GAME_ID
    snprintf(g_title, sizeof g_title, "%s", DM_GAME_ID);
    if (dm_control_read(LAN_NACP_LCID, ids, sizeof ids, NULL, 0)) memset(ids, 0, sizeof ids);
    if (!ids[0]) ids[0] = DM_GAME_PROGRAM_ID;
#endif
    lcid_set(ids, LAN_LCID_MAX);
    if (strlen(g_title) != 16 || strspn(g_title, "0123456789abcdefABCDEF") != 16) g_title[0] = 0;
    for (char *p = g_title; *p; p++) if (*p >= 'a' && *p <= 'f') *p -= 'a' - 'A';
}

static void parse_explicit(void) {
    g_nexplicit = 0;
    const char *s = getenv("DM_LAN_PEERS");
    if (s && *s) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s", s);
        char *save = NULL;
        static int logged_peer;
        for (char *tok = strtok_r(buf, ",; \t", &save); tok && g_nexplicit < DM_LAN_PEER_CAP; tok = strtok_r(NULL, ",; \t", &save)) {
            struct in_addr a;
            if (inet_pton(AF_INET, tok, &a) != 1 || !route_for(a.s_addr)) {
                if (!logged_peer) fprintf(stderr, "lan: %s is not an address on this Wi-Fi or Ethernet\n", tok);
                logged_peer = 1;
                continue;
            }
            int seen = 0;
            for (int i = 0; i < g_nexplicit; i++) if (g_explicit[i] == a.s_addr) seen = 1;
            if (!seen) g_explicit[g_nexplicit++] = a.s_addr;
        }
    }
    char line[256];
    int n = snprintf(line, sizeof line, "%d", g_nexplicit);
    for (int i = 0; i < g_nexplicit && n > 0 && n < (int)sizeof line; i++) {
        char ip[INET_ADDRSTRLEN];
        n += snprintf(line + n, sizeof line - (size_t)n, "%s%s", i ? " " : ": ", ip_text(g_explicit[i], ip));
    }
    if (!g_explicit_said || strcmp(line, g_explicit_logged)) {
        fprintf(stderr, "lan: explicit peers %s\n", line);
        snprintf(g_explicit_logged, sizeof g_explicit_logged, "%s", line);
        g_explicit_said = 1;
    }
    republish();
}

static void svc_publish(lan_svc *k, uint32_t addr, const char *why) {
    if (k->addr == addr) return;
    char ip[INET_ADDRSTRLEN];
    if (addr) {
        fprintf(stderr, "lan: http peer %s instance=%s title=%s iface=%s%s\n", ip_text(addr, ip),
                k->id, k->title, g_wifi_name, k->addr ? " (address changed)" : "");
    } else if (why) {
        fprintf(stderr, "lan: http removed %s reason=%s\n", ip_text(k->addr, ip), why);
    }
    k->addr = addr;
    republish();
}

// ---------------------------------------------------------------- TXT and answer rules (portable; lan_discovery.m's txt_match/answer_ok)
// AvahiStringList entries read "key=value"; avahi_string_list_find walks them for us.
static int txt_value(AvahiStringList *txt, const char *key, char *out, size_t n) {
    out[0] = 0;
    if (!txt || !lan_avahi_load()) return 0;
    AvahiStringList *node = g_ava.string_list_find(txt, key);
    if (!node) return 0;
    const char *text = g_ava.string_list_get_text(node);
    if (!text) return 0;
    const char *eq = strchr(text, '=');
    if (!eq) return 0;
    size_t len = strlen(eq + 1);
    if (len >= n) return 0;
    memcpy(out, eq + 1, len + 1);
    return 1;
}
// On Horizon a game's nn::ldn networks and scans name a LocalCommunicationId of its control data
// (AutoLocalCommunicationId the first, hle_ldn.c), so two games meet only on an ID both list, as Pokemon Scarlet and
// Violet are reported to (#3807). A peer's nxlcid that is not 1 to LAN_LCID_MAX IDs of 16 uppercase hex digits shares
// nothing.
static int lcid_shared(AvahiStringList *txt) {
    char list[LAN_LCID_MAX * 17];
    if (!g_nlcid || !txt_value(txt, "nxlcid", list, sizeof list)) return 0;
    int shared = 0;
    for (const char *p = list;; p += 17) {
        if (strspn(p, "0123456789ABCDEF") != 16 || (p[16] && p[16] != ',')) return 0;
        uint64_t v = strtoull(p, NULL, 16);
        for (int j = 0; j < g_nlcid; j++) shared |= g_lcid[j] == v;
        if (!p[16]) return shared;
    }
}
// TXT before any connection: only this protocol and version, this game or one that shares a LocalCommunicationId with it,
// a well-formed ID that the service name carries, and not this process. Anything else on _http._tcp (printers, cameras,
// other apps) is never contacted.
static int txt_match(AvahiStringList *txt, const char *name, char *id_out, char *title_out) {
    char proto[32], ver[8], want_ver[8], id[17], title[24], path[64];
    if (!txt || !txt_value(txt, "nxproto", proto, sizeof proto) || strcmp(proto, DM_LAN_PROTO)) return 0;
    snprintf(want_ver, sizeof want_ver, "%d", DM_LAN_VERSION);
    if (!txt_value(txt, "nxver", ver, sizeof ver) || strcmp(ver, want_ver)) return 0;
    if (!txt_value(txt, "nxid", id, sizeof id) || strlen(id) != 16 || strspn(id, "0123456789abcdef") != 16) return 0;
    if (!g_title[0] || !txt_value(txt, "nxtitle", title, sizeof title) || strlen(title) != 16 ||
        strspn(title, "0123456789ABCDEF") != 16 || !strcmp(id, g_id)) return 0;
    if (strcmp(title, g_title) && !lcid_shared(txt)) return 0;
    if (!txt_value(txt, "path", path, sizeof path) || strcmp(path, DM_LAN_HTTP_PATH)) return 0;
    char expect[32];
    snprintf(expect, sizeof expect, "nxnative-%s", id);
    size_t prefix = strlen(expect);
    if (strncmp(name, expect, prefix)) return 0;
    const char *suffix = name + prefix;
    if (*suffix) {   // the daemon may append " (2)" on a name clash.
        if (strncmp(suffix, " (", 2)) return 0;
        size_t n = strspn(suffix + 2, "0123456789");
        if (!n || strcmp(suffix + 2 + n, ")")) return 0;
    }
    memcpy(id_out, id, sizeof id);
    memcpy(title_out, title, 17);
    return 1;
}

// A browsed service takes a slot under its name, with the ID and title its TXT gave.
static void svc_admit(lan_svc *k, const char *name, const char *id, const char *title) {
    snprintf(k->name, sizeof k->name, "%s", name);
    snprintf(k->id, sizeof k->id, "%s", id);
    snprintf(k->title, sizeof k->title, "%s", title);
}
// A later TXT of the service (its resolve) must still match and name the same ID and title.
static int svc_txt_same(const lan_svc *k, AvahiStringList *txt) {
    char id[17], title[17];
    return txt_match(txt, k->name, id, title) && !strcmp(id, k->id) && !strcmp(title, k->title);
}

static void svc_release(lan_svc *k) {
    if (k->resolve) { g_ava.service_resolver_free(k->resolve); k->resolve = NULL; }
    if (k->fd >= 0) { close(k->fd); k->fd = -1; }
    k->phase = SVC_IDLE;
    k->acc_len = 0;
}
static void svc_clear(lan_svc *k, const char *why) {
    svc_release(k);
    svc_publish(k, 0, why);
    *k = (lan_svc){0};
    k->fd = -1;
}

// A service that stops answering can be the cached record of a game that left without a goodbye. Browsing again makes
// the daemon flush it from every cache when nobody answers, and the browser then removes it. Once per service.
static void svc_reconfirm(lan_svc *k) {
    (void)k;
    if (k->reconfirmed) return;
    k->reconfirmed = 1;
    if (g_browser) { g_ava.service_browser_free(g_browser); g_browser = NULL; }
}
static void svc_done(lan_svc *k, uint32_t addr, const char *why) {
    svc_release(k);
    int64_t now = now_ms();
    if (addr) {
        k->fails = 0;
        svc_publish(k, addr, NULL);
        k->due_ms = now + LAN_RECHECK_MS;
        return;
    }
    if (!k->fails && !k->addr && g_logged_fail < LAN_SVC_MAX) {
        g_logged_fail++;
        fprintf(stderr, "lan: found %s on %s but HTTP validation failed (%s)\n", k->name, g_wifi_name, why);
    }
    if (k->fails < 6) k->fails++;
    if (k->fails >= LAN_FAILS) {
        if (k->addr) svc_publish(k, 0, why);
        svc_reconfirm(k);
    }
    k->due_ms = now + (int64_t)LAN_RETRY_MS * (k->addr ? 1 : k->fails);
}

// Whole once Content-Length bytes of body arrived, or at the close when the head has none. Returns 0 while more is
// needed, else 1 with *body/*body_len the body of an HTTP/1.x 200 answer, or NULL for any other answer.
static int http_whole(const char *acc, size_t len, int closed, const char **body, size_t *body_len) {
    *body = NULL;
    *body_len = 0;
    const char *end = NULL;
    for (size_t i = 0; i + 3 < len; i++) if (!memcmp(acc + i, "\r\n\r\n", 4)) { end = acc + i; break; }
    if (!end) return closed;
    size_t head_len = (size_t)(end - acc);
    if (head_len < 16 || (memcmp(acc, "HTTP/1.1 200 ", 13) && memcmp(acc, "HTTP/1.0 200 ", 13))) return 1;
    long long length = -1;
    for (size_t pos = 0; pos < head_len;) {
        const char *eol = memchr(acc + pos, '\r', head_len - pos);
        size_t line_len = eol ? (size_t)(eol - (acc + pos)) : head_len - pos;
        if (pos) {   // header lines only (pos 0 is the status line)
            const char *colon = memchr(acc + pos, ':', line_len);
            if (!colon) return 1;
            size_t name_len = (size_t)(colon - (acc + pos));
            const char *name = acc + pos;
            if ((name_len == 17 && !strncasecmp(name, "Transfer-Encoding", 17))) return 1;   // this protocol's answers are never chunked
            if (name_len == 14 && !strncasecmp(name, "Content-Length", 14)) {
                const char *p = colon + 1, *le = acc + pos + line_len;
                while (p < le && (*p == ' ' || *p == '\t')) p++;
                int neg = 0;
                if (p < le && *p == '-') { neg = 1; p++; }
                if (p >= le || *p < '0' || *p > '9') return 1;
                long long n = 0;
                while (p < le && *p >= '0' && *p <= '9') { n = n * 10 + (*p++ - '0'); if (n > LAN_RESP_MAX) return 1; }
                while (p < le && (*p == ' ' || *p == '\t')) p++;
                if (length >= 0 || p != le || (neg && n != 0)) return 1;
                length = neg ? -n : n;
            }
        }
        pos += line_len + 2;
    }
    size_t start = head_len + 4, have = len > start ? len - start : 0;
    if (length >= 0 && have >= (size_t)length) {
        *body = acc + start;
        *body_len = (size_t)length;
        return 1;
    }
    if (!closed) return 0;
    if (length < 0 && have) { *body = acc + start; *body_len = have; }
    else if (length < 0) { *body = acc + start; *body_len = 0; }
    return 1;
}

// Minimal JSON object field reads for the fixed shape of our own answer (the values compared are plain tokens: a hex
// TItle ID, a hex instance, the protocol string; an escaped spelling simply fails to match, as a wrong value would).
static const char *json_field(const char *s, size_t len, const char *key) {
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t plen = strlen(pat);
    for (size_t i = 0; i + plen < len; i++) {
        if (!memcmp(s + i, pat, plen)) {
            const char *p = s + i + plen;
            while (p < s + len && (*p == ' ' || *p == '\t')) p++;
            if (p >= s + len || *p != ':') return NULL;
            p++;
            while (p < s + len && (*p == ' ' || *p == '\t')) p++;
            return p <= s + len ? p : NULL;
        }
    }
    return NULL;
}
static int json_string_field(const char *s, size_t len, const char *key, const char *want) {
    const char *p = json_field(s, len, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t n = strlen(want);
    return (size_t)(s + len - p) > n && !memcmp(p, want, n) && p[n] == '"';
}
// The answer must be this protocol's JSON naming the same instance and title as the TXT record.
static int answer_ok(const char *body, size_t len, const lan_svc *k) {
    if (!body) return 0;
    if (!json_string_field(body, len, "proto", DM_LAN_PROTO)) return 0;
    const char *v = json_field(body, len, "version");
    if (!v || (*v != '-' && (*v < '0' || *v > '9'))) return 0;
    char *endp = NULL;
    long n = strtol(v, &endp, 10);
    if (endp == v || n != DM_LAN_VERSION) return 0;
    if (endp < body + len && (*endp == '.' || *endp == 'e' || *endp == 'E' || *endp == '+' || *endp == '-')) return 0;
    return json_string_field(body, len, "instance", k->id) && json_string_field(body, len, "title", k->title);
}

// ---------------------------------------------------------------- HTTP: the endpoint this game answers
static void capabilities_body(char *out, size_t n) {
    snprintf(out, n, "{\"capabilities\":[\"udp-roster/1\"],\"instance\":\"%s\",\"platform\":\"Linux\",\"proto\":\"%s\",\"title\":\"%s\",\"version\":%d}",
             g_id, DM_LAN_PROTO, g_title, DM_LAN_VERSION);
}
static void in_close(lan_in *c) {
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
}
static void serve_reply(lan_in *c, const char *head, size_t head_len) {
    // The request line (up to the first CR or LF) split on single spaces, empties kept (lan_discovery.m).
    char line[LAN_REQ_MAX + 1];
    size_t n = head_len < LAN_REQ_MAX ? head_len : LAN_REQ_MAX;
    for (size_t i = 0; i < n; i++) if (head[i] == '\r' || head[i] == '\n') { n = i; break; }
    memcpy(line, head, n);
    line[n] = 0;
    int parts = 1;
    for (size_t i = 0; i < n; i++) if (line[i] == ' ') parts++;
    char *tok[3] = { NULL, NULL, NULL };
    {
        char *p = line;
        for (int i = 0; i < parts && i < 3; i++) {
            tok[i] = p;
            char *sp = strchr(p, ' ');
            if (sp) *sp = 0, p = sp + 1;
        }
    }
    int ok = parts == 3 && tok[0] && !strcmp(tok[0], "GET") && !strcmp(tok[1], DM_LAN_HTTP_PATH) && tok[2] && !strncmp(tok[2], "HTTP/1.", 7);
    char body[512];
    if (ok) capabilities_body(body, sizeof body);
    else snprintf(body, sizeof body, "{}");
    char resp[768];
    int rlen = snprintf(resp, sizeof resp, "HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                        ok ? "200 OK" : (parts == 3 ? "404 Not Found" : "400 Bad Request"), strlen(body), body);
    if (rlen > 0) {
        ssize_t w = send(c->fd, resp, (size_t)rlen, MSG_NOSIGNAL);
        (void)w;
    }
    in_close(c);
}
static void http_serve_step(void) {
    if (g_listen_fd >= 0) {
        for (;;) {
            int fd = accept4(g_listen_fd, NULL, NULL, SOCK_NONBLOCK);
            if (fd < 0) break;
            int slot = -1;
            for (int i = 0; i < LAN_IN_MAX; i++) if (g_in[i].fd < 0) { slot = i; break; }
            if (slot < 0) { close(fd); continue; }
            struct sockaddr_in peer;
            socklen_t plen = sizeof peer;
            if (getpeername(fd, (struct sockaddr *)&peer, &plen) || peer.sin_family != AF_INET || !on_wifi(peer.sin_addr.s_addr)) { close(fd); continue; }
            g_in[slot].fd = fd;
            g_in[slot].len = 0;
            g_in[slot].due = now_ms() + LAN_IO_MS;
        }
    }
    int64_t now = now_ms();
    for (int i = 0; i < LAN_IN_MAX; i++) {
        lan_in *c = &g_in[i];
        if (c->fd < 0) continue;
        if (now >= c->due) { in_close(c); continue; }
        char buf[512];
        ssize_t r = recv(c->fd, buf, sizeof buf, 0);
        if (r > 0) {
            size_t take = (size_t)r < LAN_REQ_MAX - c->len ? (size_t)r : LAN_REQ_MAX - c->len;
            memcpy(c->acc + c->len, buf, take);
            c->len += take;
            const char *end = NULL;
            for (size_t j = 0; j + 3 < c->len; j++) if (!memcmp(c->acc + j, "\r\n\r\n", 4)) { end = c->acc + j; break; }
            if (end) serve_reply(c, c->acc, (size_t)(end - c->acc));
            else if (c->len >= LAN_REQ_MAX) in_close(c);
        } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            in_close(c);
        }
    }
}

// ---------------------------------------------------------------- HTTP: validating a discovered service
static void svc_kick(void);   // below, with the browse

// TCP to the numeric address the resolve approved, on the Wi-Fi interface only (SO_BINDTODEVICE).
static int svc_dial(lan_svc *k, uint32_t addr_be) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
    if (fd < 0) return 0;
    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, g_wifi_name, strlen(g_wifi_name) + 1);
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(k->port), .sin_addr.s_addr = addr_be };
    k->peer_addr = addr_be;
    k->acc_len = 0;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) && errno != EINPROGRESS) { close(fd); return 0; }
    k->fd = fd;
    k->phase = SVC_CONNECTING;
    return 1;
}
static void svc_send_request(lan_svc *k) {
    char ip[INET_ADDRSTRLEN], req[256];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%u\r\nAccept: application/json\r\nUser-Agent: nxnative-lan/%d\r\nConnection: close\r\n\r\n",
                     DM_LAN_HTTP_PATH, ip_text(k->peer_addr, ip), (unsigned)k->port, DM_LAN_VERSION);
    ssize_t w = n > 0 ? send(k->fd, req, (size_t)n, MSG_NOSIGNAL) : -1;
    if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { svc_done(k, 0, "unreachable"); svc_kick(); return; }
    k->phase = SVC_READING;
}

// The service's resolve answered: SRV, TXT and (with aprotocol INET) the IPv4 address in one FOUND. The TXT must
// still match and name the same ID and title as admitted; only an address on the Wi-Fi subnet goes on to TCP.
static void svc_resolved(lan_svc *k, int iface, const char *host, const lan_avahi_address *addr, uint16_t port, AvahiStringList *txt) {
    size_t host_len = host ? strlen(host) : 0;
    int host_ok = host_len > 7 && !strcasecmp(host + host_len - 7, ".local.");
    char id[17], title[17];
    int same = k->id[0] ? svc_txt_same(k, txt) : (txt_match(txt, k->name, id, title) && (svc_admit(k, k->name, id, title), 1));
    if (iface != (int)g_wifi_index || !host_ok || !port || !same || !addr || addr->proto != LAN_AVAHI_INET) {
        svc_done(k, 0, "resolve");
        svc_kick();
        return;
    }
    uint32_t addr_be;
    memcpy(&addr_be, addr->data, 4);
    if (!on_wifi(addr_be)) {
        svc_done(k, 0, "off-subnet");
        svc_kick();
        return;
    }
    k->port = port;
    if (k->resolve) { g_ava.service_resolver_free(k->resolve); k->resolve = NULL; }
    if (!svc_dial(k, addr_be)) { svc_done(k, 0, "unreachable"); svc_kick(); }
}
static void svc_resolver_cb(AvahiServiceResolver *r, int iface, int proto, int event, const char *name, const char *type,
                            const char *domain, const char *host, const lan_avahi_address *addr, uint16_t port,
                            AvahiStringList *txt, int flags, void *userdata) {
    (void)name; (void)type; (void)domain; (void)proto; (void)flags;
    lan_svc *k = userdata;
    if (!k || k->resolve != r) return;
    if (event == LAN_AVAHI_RESOLVER_FOUND) svc_resolved(k, iface, host, addr, port, txt);
    else { svc_done(k, 0, "resolve"); svc_kick(); }
}

// One validation: resolve, approve the address, then one HTTP exchange, all within LAN_IO_MS.
static void svc_exchange(lan_svc *k, int64_t now) {
    k->phase = SVC_RESOLVING;
    k->due_ms = now + LAN_IO_MS;
    k->resolve = g_ava.service_resolver_new(g_client, (int)g_wifi_index, LAN_AVAHI_INET, k->name, DM_LAN_SERVICE, NULL, LAN_AVAHI_INET, 0, svc_resolver_cb, k);
    if (!k->resolve) svc_done(k, 0, "resolve");
}

// A free entry, else the failing service that has waited longest for its next try. Validated services, services not
// tried yet and validations in flight keep their entries.
static lan_svc *svc_room(void) {
    lan_svc *victim = NULL;
    for (int i = 0; i < LAN_SVC_MAX; i++) {
        lan_svc *k = &g_svc[i];
        if (!k->name[0]) return k;
        if (!k->addr && k->phase == SVC_IDLE && k->fails && (!victim || k->due_ms > victim->due_ms)) victim = k;
    }
    return victim;
}

// Start due validations, at most LAN_OUT_MAX at once. The browser reports only changes, so a matching service that
// found no entry is not reported again: when one did not fit and there is room, a second short browse replays the
// current results beside the live one, at most once per LAN_RECHECK_MS.
static AvahiServiceBrowser *browse_start(void);
static void svc_kick(void) {
    int64_t now = now_ms();
    int out = 0;
    for (int i = 0; i < LAN_SVC_MAX; i++) out += g_svc[i].phase != SVC_IDLE;
    for (int i = 0; i < LAN_SVC_MAX && out < LAN_OUT_MAX; i++) {
        lan_svc *k = &g_svc[i];
        if (!k->name[0] || k->phase != SVC_IDLE || k->due_ms > now) continue;
        svc_exchange(k, now);
        out += k->phase != SVC_IDLE;
    }
    if (g_overflow && !g_refill && now >= g_refill_after && svc_room()) {
        g_refill_after = now + LAN_RECHECK_MS;
        g_refill = browse_start();
        if (g_refill) { g_overflow = 0; g_refill_due = now + LAN_IO_MS; }
    }
}

// A result of the live browse or of a replay. Both report removals; a replay's additions fill free entries, or take the
// place of a service that keeps failing. (Avahi's browse carries no TXT: admission finishes in the resolve, where
// txt_match runs; a slot here holds only the name until then.)
static void svc_update(const char *name, int is_new) {
    if (!name || strnlen(name, 64) == 64) return;
    for (int i = 0; i < LAN_SVC_MAX; i++) {
        lan_svc *k = &g_svc[i];
        if (strcmp(k->name, name)) continue;
        if (!is_new) svc_clear(k, "gone");
        return;
    }
    if (!is_new) return;
    lan_svc *k = svc_room();
    if (!k || k->name[0]) {
        if (!g_logged_full) fprintf(stderr, "lan: http peer table full (%d); services that do not fit wait for a replay of the browse\n", LAN_SVC_MAX);
        g_logged_full = 1;
        g_overflow = 1;
        if (!k) return;
        svc_clear(k, NULL);
    }
    svc_admit(k, name, "", "");
    k->due_ms = 0;
    svc_kick();
}

static void svc_step(void) {
    int64_t now = now_ms();
    for (int i = 0; i < LAN_SVC_MAX; i++) {
        lan_svc *k = &g_svc[i];
        if (k->phase == SVC_IDLE) continue;
        if (now >= k->due_ms) { svc_done(k, 0, "timeout"); continue; }
        if (k->phase == SVC_CONNECTING && k->fd >= 0) {
            struct pollfd pfd = { k->fd, POLLOUT, 0 };
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP))) {
                int err = 0;
                socklen_t elen = sizeof err;
                if (!getsockopt(k->fd, SOL_SOCKET, SO_ERROR, &err, &elen)) {
                    if (err) { svc_done(k, 0, "unreachable"); svc_kick(); continue; }
                    svc_send_request(k);
                    continue;
                }
            }
        }
        if (k->phase == SVC_READING && k->fd >= 0) {
            char buf[1024];
            ssize_t r = recv(k->fd, buf, sizeof buf, 0);
            if (r > 0) {
                size_t room = sizeof k->acc - k->acc_len;
                if ((size_t)r > room) r = (ssize_t)room;
                memcpy(k->acc + k->acc_len, buf, (size_t)r);
                k->acc_len += (size_t)r;
                if (k->acc_len > LAN_RESP_MAX) { svc_done(k, 0, "oversized"); svc_kick(); continue; }
                const char *body;
                size_t blen;
                if (http_whole(k->acc, k->acc_len, 0, &body, &blen)) {
                    int ok = body && answer_ok(body, blen, k) && on_wifi(k->peer_addr);
                    svc_done(k, ok ? k->peer_addr : 0, ok ? NULL : "invalid");
                    svc_kick();
                }
            } else if (r == 0) {
                const char *body;
                size_t blen;
                int whole = http_whole(k->acc, k->acc_len, 1, &body, &blen);
                int ok = whole && body && answer_ok(body, blen, k) && on_wifi(k->peer_addr);
                svc_done(k, ok ? k->peer_addr : 0, ok ? NULL : "invalid");
                svc_kick();
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                svc_done(k, 0, "unreachable");
                svc_kick();
            }
        }
    }
}

// ---------------------------------------------------------------- HTTP: start and stop on the discovery interface
static void http_stop(const char *why) {
    if (g_refill) { g_ava.service_browser_free(g_refill); g_refill = NULL; }
    if (g_browser) { g_ava.service_browser_free(g_browser); g_browser = NULL; }
    if (g_group) { g_ava.entry_group_reset(g_group); g_ava.entry_group_free(g_group); g_group = NULL; }
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    for (int i = 0; i < LAN_SVC_MAX; i++) svc_clear(&g_svc[i], why);
    for (int i = 0; i < LAN_IN_MAX; i++) in_close(&g_in[i]);
    g_overflow = 0;
    g_http_due = g_refill_due = g_refill_after = 0;
}
static void http_error(int failed) {
    if (!failed) return;
    http_stop(NULL);
    g_http_due = now_ms() + LAN_RETRY_MS;
}

static void browser_cb(AvahiServiceBrowser *b, int iface, int proto, int event, const char *name, const char *type,
                       const char *domain, int flags, void *userdata) {
    (void)type; (void)domain; (void)flags; (void)userdata;
    if (b == g_refill) {
        if (event == LAN_AVAHI_BROWSER_FAILURE) {
            g_ava.service_browser_free(b);
            g_refill = NULL;
            g_refill_due = 0;
            g_overflow = 1;
            return;
        }
    } else if (b != g_browser) return;
    if (event == LAN_AVAHI_BROWSER_NEW) {
        if (iface == (int)g_wifi_index && proto == LAN_AVAHI_INET) svc_update(name, 1);
    } else if (event == LAN_AVAHI_BROWSER_REMOVE) {
        svc_update(name, 0);
    } else if (event == LAN_AVAHI_BROWSER_FAILURE && b == g_browser) {
        http_error(1);
    }
}
static AvahiServiceBrowser *browse_start(void) {
    if (!g_client || g_client_state != LAN_AVAHI_CLIENT_RUNNING) return NULL;
    return g_ava.service_browser_new(g_client, (int)g_wifi_index, LAN_AVAHI_INET, DM_LAN_SERVICE, NULL, 0, browser_cb, NULL);
}

// The TXT this game advertises; nxlcid only when its control data lists an ID.
static AvahiStringList *advert_txt(void) {
    char ver[8];
    snprintf(ver, sizeof ver, "%d", DM_LAN_VERSION);
    const char *keys[][2] = { { "txtvers", "1" }, { "nxproto", DM_LAN_PROTO }, { "nxver", ver }, { "nxid", g_id }, { "nxtitle", g_title },
                              { "path", DM_LAN_HTTP_PATH }, { "nxlcid", g_lcid_text } };
    AvahiStringList *txt = NULL;
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++)
        if (keys[k][1][0]) txt = g_ava.string_list_add_pair(txt, keys[k][0], keys[k][1]);
    return txt;
}

static void group_cb(AvahiEntryGroup *g, int state, void *userdata) {
    (void)userdata;
    if (g == g_group && state == LAN_AVAHI_GROUP_FAILURE) http_error(1);
}
static void client_cb(AvahiClient *c, int state, void *userdata) {
    (void)userdata;
    if (g_client && c != g_client) return;
    if (!c) return;
    g_client_state = state;   // also fires during avahi_client_new, before g_client is assigned: accept it
    if (state == LAN_AVAHI_CLIENT_RUNNING) {
        // (Re)start discovery on the current interface; http_start's guards make this a no-op while running.
        extern void lan_http_start(void);
        lan_http_start();
    } else if (state == LAN_AVAHI_CLIENT_FAILURE) {
        http_error(1);
    }
}

static int open_listener(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    // Bound to the interface's address (and the accept path checks on_wifi, as lan_discovery.m's serve does);
    // no SO_BINDTODEVICE here: a device-bound listener ignores traffic the kernel delivers locally, which is
    // every packet from this machine — remote peers arrive on the address either way.
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = 0, .sin_addr.s_addr = g_wifi_addr };
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 8)) { close(fd); return -1; }
    socklen_t slen = sizeof sa;
    if (getsockname(fd, (struct sockaddr *)&sa, &slen)) { close(fd); return -1; }
    g_listen_port = ntohs(sa.sin_port);
    return fd;
}

void lan_http_start(void) {
    if (!atomic_load(&g_running) || !g_wifi_index || g_listen_fd >= 0 || g_http_due) return;
    ensure_instance();
    if (!g_title[0]) {
        if (!g_logged_title) fprintf(stderr, "lan: http discovery disabled (missing game title ID)\n");
        g_logged_title = 1;
        return;
    }
    if (!g_client) return;   // client_cb starts it when the daemon connects
    if (g_client_state < 0) g_client_state = g_ava.client_get_state(g_client);
    if (g_client_state != LAN_AVAHI_CLIENT_RUNNING) return;
    g_listen_fd = open_listener();
    if (g_listen_fd < 0) { http_error(1); return; }
    g_group = g_ava.entry_group_new(g_client, group_cb, NULL);
    AvahiStringList *txt = advert_txt();
    int ok = g_group && txt && !g_ava.entry_group_add_service_strlst(g_group, (int)g_wifi_index, LAN_AVAHI_INET, 0,
                                                                     g_instance, DM_LAN_SERVICE, NULL, NULL, g_listen_port, txt, (char *)NULL)
        && !g_ava.entry_group_commit(g_group);
    if (txt) g_ava.string_list_free(txt);
    if (!ok) { http_error(1); return; }
    g_browser = browse_start();
    if (!g_browser) http_error(1);
}
static void http_start(void) { lan_http_start(); }

// ---------------------------------------------------------------- interfaces
// 1 for a Wi-Fi interface, 2 for wired Ethernet, 0 for anything else (tunnels, cellular, loopback's sysfs type...).
static int iface_kind(const char *name) {
    char path[128];
    struct stat st;
    snprintf(path, sizeof path, "/sys/class/net/%s/wireless", name);
    if (!stat(path, &st)) return 1;
    snprintf(path, sizeof path, "/sys/class/net/%s/phy80211", name);
    if (!lstat(path, &st)) return 1;
    snprintf(path, sizeof path, "/sys/class/net/%s/type", name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int type = -1;
    if (fscanf(f, "%d", &type) != 1) type = -1;
    fclose(f);
    return type == 1 ? 2 : 0;   // ARPHRD_ETHER
}

// The routes the transport may use: this device's IPv4 subnets on the Wi-Fi and wired interfaces present.
// Discovery uses the first Wi-Fi interface in getifaddrs order, else the first wired one.
static void take_interfaces(void) {
    struct ifaddrs *list = NULL;
    lan_routes next = {0};
    lan_if disc_route = {0};
    char disc_name[IF_NAMESIZE] = "";
    int disc_wifi = 0, disc_priority = 1000;
    if (!getifaddrs(&list)) {
        for (struct ifaddrs *p = list; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            uint32_t addr = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
            if (next.nlocal == LAN_LOCAL_MAX) { next = (lan_routes){0}; disc_route = (lan_if){0}; break; }
            next.local[next.nlocal++] = addr;
            if (!addr || !p->ifa_name || !p->ifa_netmask || !(p->ifa_flags & IFF_UP) ||
                (p->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) continue;
            int kind = iface_kind(p->ifa_name);
            if (!kind) continue;
            unsigned idx = if_nametoindex(p->ifa_name);
            if (!idx) continue;
            uint32_t mask = ((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr;
            if (!mask) continue;
            lan_if route = { idx, addr, mask, kind == 1 };
            if (next.nif < LAN_IF_MAX) next.ifs[next.nif++] = route;
            int priority = kind == 1 ? 0 : 1;   // any Wi-Fi beats any wired; order within a kind is getifaddrs order
            if (priority < disc_priority) {
                disc_priority = priority;
                disc_route = route;
                disc_wifi = kind == 1;
                snprintf(disc_name, sizeof disc_name, "%s", p->ifa_name);
            }
        }
        freeifaddrs(list);
    }
    if (disc_route.index) {
        int i = 0;
        while (i < next.nif && (next.ifs[i].index != disc_route.index || next.ifs[i].addr != disc_route.addr)) i++;
        if (i == LAN_IF_MAX) i--;
        else if (i == next.nif) next.nif++;
        next.ifs[i] = next.ifs[0];
        next.ifs[0] = disc_route;
        next.wifi_index = disc_route.index;
    }
    pthread_mutex_lock(&g_route_lock);
    g_routes = next;
    pthread_mutex_unlock(&g_route_lock);
    int wifi_same = disc_route.addr == g_wifi_addr && disc_route.mask == g_wifi_mask && disc_route.index == g_wifi_index;
    if (!wifi_same) {
        if (g_wifi_index) http_stop("interface");
        g_http_refused = 0;
        g_wifi_index = disc_route.index;
        g_wifi_addr = disc_route.addr;
        g_wifi_mask = disc_route.mask;
        g_wifi_is_wifi = disc_wifi;
        atomic_store(&g_wifi_config, ((uint64_t)g_wifi_addr << 32) | g_wifi_mask);
        snprintf(g_wifi_name, sizeof g_wifi_name, "%s", disc_route.index ? disc_name : "");
        if (g_wifi_index) {
            char ip[INET_ADDRSTRLEN];
            fprintf(stderr, "lan: on-link %s %s/%d %s\n", g_wifi_name, ip_text(g_wifi_addr, ip), prefix_of(g_wifi_mask), disc_wifi ? "wifi" : "wired");
            g_wifi_said = 0;
        } else if (!g_wifi_said) {
            fprintf(stderr, "lan: on-link none (no Wi-Fi IPv4 address); http discovery waits for one\n");
            g_wifi_said = 1;
        }
    }
    for (int i = 0; i < LAN_SVC_MAX; i++) {
        if (g_svc[i].addr && !on_wifi(g_svc[i].addr)) svc_publish(&g_svc[i], 0, "interface");
    }
    parse_explicit();
    http_start();
}

// ---------------------------------------------------------------- worker
static int64_t earliest_due(void) {
    int64_t due = INT64_MAX;
    if (g_http_due && g_http_due < due) due = g_http_due;
    if (g_client_due && g_client_due < due) due = g_client_due;
    if (g_refill && g_refill_due < due) due = g_refill_due;
    for (int i = 0; i < LAN_IN_MAX; i++) if (g_in[i].fd >= 0 && g_in[i].due < due) due = g_in[i].due;
    int out = 0;
    for (int i = 0; i < LAN_SVC_MAX; i++) out += g_svc[i].phase != SVC_IDLE;
    for (int i = 0; i < LAN_SVC_MAX; i++) {
        lan_svc *k = &g_svc[i];
        if (k->name[0] && (k->phase != SVC_IDLE || out < LAN_OUT_MAX) && k->due_ms < due) due = k->due_ms;
    }
    if (g_overflow && !g_refill && g_refill_after < due && svc_room()) due = g_refill_after;
    return due;
}
static int nl_open(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0) return -1;
    struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR };
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa)) { close(fd); return -1; }
    return fd;
}
static void nl_step(void) {
    if (g_nl_fd < 0) return;
    char buf[4096];
    ssize_t r;
    int changed = 0;
    while ((r = recv(g_nl_fd, buf, sizeof buf, MSG_DONTWAIT)) > 0) changed = 1;
    if (changed) take_interfaces();
}

static void *lan_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < LAN_SVC_MAX; i++) g_svc[i].fd = -1;
    for (int i = 0; i < LAN_IN_MAX; i++) g_in[i].fd = -1;
    if (!lan_avahi_load()) {
        fprintf(stderr, "lan: http discovery unavailable (libavahi-client not loaded); typed peers still work\n");
        atomic_store(&g_running, 0);
        return NULL;
    }
    g_poll = g_ava.simple_poll_new();
    if (!g_poll) { atomic_store(&g_running, 0); return NULL; }
    g_nl_fd = nl_open();
    take_interfaces();
    while (atomic_load_explicit(&g_running, memory_order_acquire)) {
        int64_t now = now_ms();
        if (g_client && g_client_state == LAN_AVAHI_CLIENT_FAILURE) {
            g_ava.client_free(g_client);
            g_client = NULL;
            g_client_state = -1;
            g_client_due = now + LAN_RETRY_MS;   // the daemon may come back; try again then
        }
        if (!g_client && now >= g_client_due) {
            int err = 0;
            g_client = g_ava.client_new(g_poll, 0, client_cb, NULL, &err);
            g_client_tried = 1;
            if (!g_client) g_client_due = now + LAN_RETRY_MS;
            else http_start();
        }
        if (g_http_due && g_http_due <= now) { g_http_due = 0; http_start(); }
        if (g_refill && g_refill_due && g_refill_due <= now) {
            g_ava.service_browser_free(g_refill);
            g_refill = NULL;
            g_refill_due = 0;
        }
        if (!g_browser && g_listen_fd >= 0 && g_client_state == LAN_AVAHI_CLIENT_RUNNING) g_browser = browse_start();   // after a reconfirm freed it
        if (atomic_exchange(&g_reparse, 0)) parse_explicit();
        nl_step();
        http_serve_step();
        svc_step();
        svc_kick();
        int timeout = 50;
        int64_t due = earliest_due();
        if (due != INT64_MAX) {
            int64_t d = due - now_ms();
            if (d < 0) d = 0;
            if (d < timeout) timeout = (int)d;
        }
        if (!g_client && g_client_due > now && g_client_due - now < timeout) timeout = (int)(g_client_due - now);
        g_ava.simple_poll_iterate(g_poll, timeout);
    }
    http_stop(NULL);
    if (g_client) { g_ava.client_free(g_client); g_client = NULL; }
    if (g_nl_fd >= 0) { close(g_nl_fd); g_nl_fd = -1; }
    g_ava.simple_poll_free(g_poll);
    g_poll = NULL;
    g_client_state = -1;
    g_client_due = 0;
    pthread_mutex_lock(&g_cache_lock);
    g_ncached = 0;
    pthread_mutex_unlock(&g_cache_lock);
    pthread_mutex_lock(&g_route_lock);
    g_routes = (lan_routes){0};
    pthread_mutex_unlock(&g_route_lock);
    atomic_store(&g_wifi_config, 0);
    g_wifi_index = g_wifi_addr = g_wifi_mask = 0;
    g_wifi_name[0] = 0;
    g_nexplicit = 0;
    return NULL;
}

// ---------------------------------------------------------------- session
static void session_begin(void) {
    if (!lan_wanted()) return;
    if (g_worker_started) return;
    atomic_store(&g_running, 1);
    g_logged_full = g_logged_fail = g_logged_title = 0;
    g_wifi_said = g_explicit_said = 0;
    fprintf(stderr, "lan: discovery http\n");
    if (pthread_create(&g_worker, NULL, lan_worker, NULL) == 0) g_worker_started = 1;
    else atomic_store(&g_running, 0);
}
static void session_stop(void) {
    if (!g_worker_started) return;
    atomic_store_explicit(&g_running, 0, memory_order_release);
    if (g_poll) g_ava.simple_poll_quit(g_poll);
    pthread_join(g_worker, NULL);
    g_worker_started = 0;
}

void dm_lan_discovery_start(void) { if (lan_wanted()) session_begin(); }
// Linux has no local-network-access permission to ask for (that prompt is Apple's); discovery needs no grant.
void dm_lan_request_access(void) { }
void dm_lan_discovery_stop(void) { session_stop(); }

int dm_lan_wifi_ipconfig(uint32_t *address, uint32_t *mask) {
    uint64_t config = atomic_load(&g_wifi_config);
    if (!config) return -1;
    if (address) *address = (uint32_t)(config >> 32);
    if (mask) *mask = (uint32_t)config;
    return 0;
}

size_t dm_lan_peer_addresses(uint32_t *out, size_t capacity) {
    if (capacity && !out) return 0;
    if (!lan_wanted()) return 0;
    pthread_mutex_lock(&g_cache_lock);
    size_t have = (size_t)g_ncached;
    size_t n = capacity && capacity < have ? capacity : have;
    if (capacity) for (size_t i = 0; i < n; i++) out[i] = g_cached[i];
    pthread_mutex_unlock(&g_cache_lock);
    return n;
}

// The Linux launcher passes DM_LAN_PEERS in the game process's environment at launch; there is no preference
// store to read back here, so this only re-parses the environment (as the Mac app does after copying the saved
// value into it).
void dm_lan_apply_saved_peers(void) {
    if (!lan_wanted()) return;
    atomic_store(&g_reparse, 1);
}

const dm_lan_hooks_t *dm_lan_hooks(void) {
    static const dm_lan_hooks_t hooks = {
        .start = dm_lan_discovery_start,
        .peer_interface = dm_lan_peer_interface,
        .peer_addresses = dm_lan_peer_addresses,
        .wifi_ipconfig = dm_lan_wifi_ipconfig,
    };
    return &hooks;
}
