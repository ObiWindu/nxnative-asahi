// Online-mode nn::ssl client (ssl_backend.h, active under DM_NETWORK=online): TLS over a duplicate of the guest's
// own connected TCP socket (net_socket.h), with OpenSSL verification (system roots plus the certificates the guest
// imported into its context; no option accepts a certificate verification rejects). Port of hle_ssl_apple.m
// (SecureTransport): same registry, limits, error numbers and result mapping. Differences forced by OpenSSL:
// TLS is capped at 1.2 as upstream (its TLS 1.3-only contexts fail closed at Create); sessions are per-connection
// when the guest's cache mode is 0, context-scoped otherwise (anchors go into a per-connection SSL_CTX, so one
// context's anchors never leak into another's). Registry objects are process-lifetime: Destroy unregisters and
// tears down but does not free, so an in-flight operation holding the pointer stays safe.
#include "ssl_backend.h"
#include "hle.h"
#include "net_socket.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SSL_MAX_CONTEXTS 64
#define SSL_MAX_CONNECTIONS 512
#define SSL_MAX_PER_CONTEXT 8
#define SSL_MAX_ANCHORS 71

typedef struct ssl_ctx {
    void *object_key;
    pthread_mutex_t lock;
    uint64_t identifier;
    unsigned version;                 // Horizon SslVersion low-16 flags (Auto 1, TLS1.0 8, 1.1 16, 1.2 32, 1.3 64)
    X509 *anchors[SSL_MAX_ANCHORS];
    uint64_t anchor_group[SSL_MAX_ANCHORS];   // the import identifier each flattened anchor came from (remove_pki)
    int nanchors, group_count;
    int has_client;                   // offline registration only; the online transport presents no client certificate (as upstream)
    uint64_t client_identifier;
} ssl_ctx_t;

typedef struct ssl_conn {
    void *object_key;
    pthread_mutex_t lock;
    _Atomic int closed;
    _Atomic int descriptor;           // dup'd native fd, -1 until set
    _Atomic int guest_descriptor;
    _Atomic uint64_t socket_generation;
    _Atomic int do_not_close;
    _Atomic uint32_t last_error, verify_error;
    SSL_CTX *ctx;
    SSL *tls;
    int close_sent;
    short wanted;
    uint64_t identifier;
    ssl_ctx_t *context;
    char hostname[256];
    unsigned io_mode, verify_options, session_cache, timeout;
    int certificate_chain, enable_alpn, handshaking, established, verified, rejected;
    uint8_t *lookahead; size_t lookahead_len, lookahead_cap;
    uint8_t *pending_write; unsigned pending_len;
    char **alpn; unsigned nalpn;
    void *certificate_buffer;
    unsigned certificate_capacity;
} ssl_conn_t;

static ssl_ctx_t *g_contexts[SSL_MAX_CONTEXTS];
static ssl_conn_t *g_connections[SSL_MAX_CONNECTIONS];
static int g_ncontexts, g_nconnections;
static uint64_t g_next_identifier;
static pthread_mutex_t g_registry = PTHREAD_MUTEX_INITIALIZER;

static uint32_t conn_error(ssl_conn_t *c, uint32_t v) { atomic_store(&c->last_error, v); return v; }
static uint64_t clock_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static int enabled(void) { return dm_net_online_enabled(); }

static ssl_ctx_t *get_context_locked(void *object) {
    for (int i = 0; i < g_ncontexts; i++) if (g_contexts[i] && g_contexts[i]->object_key == object) return g_contexts[i];
    return NULL;
}
static ssl_conn_t *get_connection_locked(void *object) {
    for (int i = 0; i < g_nconnections; i++) if (g_connections[i] && g_connections[i]->object_key == object) return g_connections[i];
    return NULL;
}
static ssl_ctx_t *get_context(void *object) {
    pthread_mutex_lock(&g_registry);
    ssl_ctx_t *found = get_context_locked(object);
    pthread_mutex_unlock(&g_registry);
    return found;
}
static ssl_conn_t *get_connection(void *object) {
    pthread_mutex_lock(&g_registry);
    ssl_conn_t *found = get_connection_locked(object);
    pthread_mutex_unlock(&g_registry);
    return found;
}
static uint64_t next_id(void) {
    pthread_mutex_lock(&g_registry);
    uint64_t id = ++g_next_identifier;
    pthread_mutex_unlock(&g_registry);
    return id;
}

static uint32_t wait_socket(ssl_conn_t *c, short events, uint64_t deadline) {
    for (;;) {
        if (atomic_load(&c->closed)) return conn_error(c, DM_SSL_BAD_SOCKET);
        uint64_t now = clock_ms();
        if (now >= deadline) return conn_error(c, DM_SSL_TIMEOUT);
        uint64_t left = deadline - now;
        int ms = left > 100 ? 100 : (int)left;
        struct pollfd p = {.fd = atomic_load(&c->descriptor), .events = events};
        dm_thread_native_wait(1);
        int n = poll(&p, 1, ms), e = errno;
        dm_thread_native_wait(0);
        if (n < 0 && e == EINTR) continue;
        if (n < 0 || atomic_load(&c->closed)) return conn_error(c, DM_SSL_BAD_SOCKET);
        if (n) return 0;
    }
}

static void teardown_connection(ssl_conn_t *c) {
    if (pthread_mutex_trylock(&c->lock) == 0) {
        if (c->tls && !c->close_sent && c->established && !c->rejected && atomic_load(&c->descriptor) >= 0) {
            SSL_shutdown(c->tls);
            c->close_sent = 1;
        }
        atomic_store(&c->closed, 1);
        pthread_mutex_unlock(&c->lock);
    } else {
        atomic_store(&c->closed, 1);
    }
    if (atomic_load(&c->descriptor) >= 0 && !atomic_load(&c->do_not_close)) {
        int guest = atomic_load(&c->guest_descriptor);
        if (guest >= 0) (void)dm_net_close_generation(guest, atomic_load(&c->socket_generation));
    }
}

uint32_t dm_ssl_finalize(void) {
    pthread_mutex_lock(&g_registry);
    ssl_conn_t *all[SSL_MAX_CONNECTIONS];
    int n = g_nconnections;
    memcpy(all, g_connections, n * sizeof *all);
    memset(g_connections, 0, sizeof g_connections);
    memset(g_contexts, 0, sizeof g_contexts);
    g_nconnections = g_ncontexts = 0;
    pthread_mutex_unlock(&g_registry);
    for (int i = 0; i < n; i++) teardown_connection(all[i]);
    return 0;
}

uint32_t dm_ssl_context_create(void *object, unsigned version) {
    if (!object) return DM_SSL_BAD_POINTER;
    // Horizon SslVersion flags: Auto (1), TlsV10 (8), TlsV11 (16), TlsV12 (32), TlsV13 (64) in the low 16 bits; bits
    // 16..31 carry the SDK API version tag. Reject unknown protocol bits and TLS 1.3-only (the transport caps at 1.2).
    unsigned flags = version & 0xffffu;
    if ((flags & ~(1u | 8u | 16u | 32u | 64u)) || !(flags & (1u | 8u | 16u | 32u))) return DM_SSL_FAIL;
    ssl_ctx_t *c = calloc(1, sizeof *c);
    if (!c) return DM_SSL_FAIL;
    pthread_mutex_init(&c->lock, NULL);
    c->object_key = object;
    c->version = flags;
    pthread_mutex_lock(&g_registry);
    if (get_context_locked(object) || g_ncontexts >= SSL_MAX_CONTEXTS) { pthread_mutex_unlock(&g_registry); free(c); return DM_SSL_FAIL; }
    c->identifier = ++g_next_identifier;
    g_contexts[g_ncontexts++] = c;
    pthread_mutex_unlock(&g_registry);
    return 0;
}

uint32_t dm_ssl_context_destroy(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    pthread_mutex_lock(&g_registry);
    int idx = -1;
    ssl_ctx_t *c = NULL;
    for (int i = 0; i < g_ncontexts; i++) if (g_contexts[i] && g_contexts[i]->object_key == object) { idx = i; c = g_contexts[i]; }
    if (!c) { pthread_mutex_unlock(&g_registry); return DM_SSL_FAIL; }
    for (int i = 0; i < g_nconnections; i++) if (g_connections[i] && g_connections[i]->context == c) { pthread_mutex_unlock(&g_registry); return DM_SSL_FAIL; }
    g_contexts[idx] = g_contexts[--g_ncontexts];
    pthread_mutex_unlock(&g_registry);
    return 0;
}

uint32_t dm_ssl_context_id(void *object, uint64_t *out) {
    if (!out || !object) return DM_SSL_BAD_POINTER;
    ssl_ctx_t *c = get_context(object);
    *out = c ? c->identifier : 0;
    return 0;
}

static int parse_certificates(const void *bytes, unsigned size, int format, X509 **out, int max) {
    if (!bytes || !size || size > 4 * 1024 * 1024 || (format != 1 && format != 2)) return -1;
    int n = 0;
    if (format == 2) {
        const unsigned char *p = bytes;
        X509 *x = d2i_X509(NULL, &p, size);
        if (!x) return -1;
        out[n++] = x;
    } else {
        BIO *bio = BIO_new_mem_buf(bytes, (int)size);
        if (!bio) return -1;
        for (;;) {
            X509 *x = PEM_read_bio_X509(bio, NULL, NULL, NULL);
            if (!x) break;
            if (n >= max) { X509_free(x); BIO_free(bio); for (int i = 0; i < n; i++) X509_free(out[i]); return -1; }
            out[n++] = x;
        }
        BIO_free(bio);
        if (!n) return -1;
    }
    return n;
}

uint32_t dm_ssl_import_server(void *object, uint64_t *id, const void *bytes, unsigned size, int format) {
    if (!object || !id || !bytes) return DM_SSL_BAD_POINTER;
    *id = 0;
    ssl_ctx_t *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    X509 *certs[SSL_MAX_ANCHORS];
    int n = parse_certificates(bytes, size, format, certs, SSL_MAX_ANCHORS);
    if (n <= 0) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (c->group_count >= SSL_MAX_ANCHORS || c->nanchors + n > SSL_MAX_ANCHORS) {
        pthread_mutex_unlock(&c->lock);
        for (int i = 0; i < n; i++) X509_free(certs[i]);
        return DM_SSL_FAIL;
    }
    uint64_t gid = next_id();
    memcpy(c->anchors + c->nanchors, certs, n * sizeof *certs);
    for (int i = 0; i < n; i++) c->anchor_group[c->nanchors + i] = gid;
    c->nanchors += n;
    c->group_count++;
    pthread_mutex_unlock(&c->lock);
    *id = gid;
    return 0;
}

uint32_t dm_ssl_remove_pki(void *object, uint64_t identifier) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_ctx_t *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    int found = 0;
    if (c->has_client && c->client_identifier == identifier) {
        c->has_client = 0;
        c->client_identifier = 0;
        found = 1;
    }
    int w = 0;
    for (int i = 0; i < c->nanchors; i++) {
        if (c->anchor_group[i] == identifier) { X509_free(c->anchors[i]); found = 1; continue; }
        c->anchors[w] = c->anchors[i]; c->anchor_group[w] = c->anchor_group[i]; w++;
    }
    if (found) { c->nanchors = w; c->group_count--; }
    pthread_mutex_unlock(&c->lock);
    return found ? 0 : DM_SSL_FAIL;
}

uint32_t dm_ssl_import_client(void *object, uint64_t *out, const void *bytes, unsigned size, const char *password, unsigned password_size) {
    if (out) *out = 0;
    if (!object || !bytes || (!password && password_size)) return DM_SSL_BAD_POINTER;
    // Only offline context setup uses this identity. Client authentication is unsupported by the online transport.
    if (enabled() || !size || size > 4 * 1024 * 1024 || password_size > 4096) return DM_SSL_FAIL;
    ssl_ctx_t *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    char *pass = malloc(password_size + 1);
    if (!pass) return DM_SSL_FAIL;
    if (password_size) memcpy(pass, password, password_size);
    pass[password_size] = 0;
    const unsigned char *p = bytes;
    PKCS12 *p12 = d2i_PKCS12(NULL, &p, size);
    EVP_PKEY *key = NULL; X509 *cert = NULL; STACK_OF(X509) *chain = NULL;
    int ok = p12 && PKCS12_parse(p12, pass, &key, &cert, &chain);
    free(pass);
    if (p12) PKCS12_free(p12);
    if (key) EVP_PKEY_free(key);
    if (cert) X509_free(cert);
    if (chain) sk_X509_pop_free(chain, X509_free);
    if (!ok) return DM_SSL_FAIL;
    uint64_t identifier = next_id();
    dm_host_mutex_lock(&c->lock);
    if (c->has_client) { pthread_mutex_unlock(&c->lock); return DM_SSL_FAIL; }
    c->has_client = 1;
    c->client_identifier = identifier;
    pthread_mutex_unlock(&c->lock);
    if (out) *out = identifier;
    return 0;
}

uint32_t dm_ssl_connection_create(void *object, void *context) {
    if (!object || !context) return DM_SSL_BAD_POINTER;
    if (!enabled()) return DM_SSL_FAIL;
    ssl_ctx_t *parent = get_context(context);
    if (!parent) return DM_SSL_FAIL;
    ssl_conn_t *c = calloc(1, sizeof *c);
    if (!c) return DM_SSL_FAIL;
    pthread_mutex_init(&c->lock, NULL);
    atomic_init(&c->descriptor, -1);
    atomic_init(&c->guest_descriptor, -1);
    atomic_init(&c->do_not_close, 0);
    atomic_init(&c->last_error, 0);
    atomic_init(&c->verify_error, 0);
    c->context = parent;
    c->object_key = object;
    c->io_mode = 1;
    c->verify_options = 3;
    c->timeout = 300000;
    pthread_mutex_lock(&g_registry);
    if (get_context_locked(context) != parent || get_connection_locked(object) || g_nconnections >= SSL_MAX_CONNECTIONS) { pthread_mutex_unlock(&g_registry); free(c); return DM_SSL_FAIL; }
    unsigned count = 0;
    for (int i = 0; i < g_nconnections; i++) if (g_connections[i] && g_connections[i]->context == parent) count++;
    if (count >= SSL_MAX_PER_CONTEXT) { pthread_mutex_unlock(&g_registry); free(c); return DM_SSL_FAIL; }
    c->identifier = ++g_next_identifier;
    g_connections[g_nconnections++] = c;
    pthread_mutex_unlock(&g_registry);
    return 0;
}

uint32_t dm_ssl_connection_destroy(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    pthread_mutex_lock(&g_registry);
    ssl_conn_t *c = NULL;
    for (int i = 0; i < g_nconnections; i++) if (g_connections[i] && g_connections[i]->object_key == object) { c = g_connections[i]; g_connections[i] = g_connections[--g_nconnections]; break; }
    pthread_mutex_unlock(&g_registry);
    if (!c) return DM_SSL_FAIL;
    teardown_connection(c);
    return 0;
}

uint32_t dm_ssl_connection_id(void *object, uint64_t *out, bool context) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    *out = c ? (context ? c->context->identifier : c->identifier) : 0;
    return 0;
}

uint32_t dm_ssl_set_socket(void *object, int guest) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (atomic_load(&c->closed) || atomic_load(&c->descriptor) >= 0) { pthread_mutex_unlock(&c->lock); return conn_error(c, DM_SSL_FAIL); }
    uint64_t generation = 0;
    int fd = dm_net_dup_native(guest, &generation);
    struct sockaddr_storage address;
    socklen_t size = sizeof address;
    int type = 0;
    socklen_t type_size = sizeof type;
    if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) || type != SOCK_STREAM || getpeername(fd, (struct sockaddr *)&address, &size)) {
        if (fd >= 0) close(fd);
        pthread_mutex_unlock(&c->lock);
        return conn_error(c, DM_SSL_BAD_SOCKET);
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    atomic_store(&c->guest_descriptor, guest);
    atomic_store(&c->socket_generation, generation);
    atomic_store(&c->descriptor, fd);
    if (atomic_load(&c->closed)) {
        if (!atomic_load(&c->do_not_close)) (void)dm_net_close_generation(guest, generation);
        pthread_mutex_unlock(&c->lock);
        return conn_error(c, DM_SSL_BAD_SOCKET);
    }
    pthread_mutex_unlock(&c->lock);
    return 0;
}

uint32_t dm_ssl_get_socket(void *object, int *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    if (atomic_load(&c->descriptor) < 0) return conn_error(c, DM_SSL_NO_SOCKET);
    *out = atomic_load(&c->guest_descriptor);
    return 0;
}

uint32_t dm_ssl_set_hostname(void *object, const char *name, unsigned size) {
    if (!object || !name) return DM_SSL_BAD_POINTER;
    if (!size || size > 255) return DM_SSL_FAIL;
    if (!name[size - 1]) size--;
    if (!size) return DM_SSL_FAIL;
    for (unsigned i = 0; i < size; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (ch < 0x20 || ch >= 0x7f) return DM_SSL_FAIL;
    }
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (c->handshaking) { pthread_mutex_unlock(&c->lock); return conn_error(c, DM_SSL_FAIL); }
    memcpy(c->hostname, name, size);
    c->hostname[size] = 0;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

uint32_t dm_ssl_get_hostname(void *object, char *out, unsigned *size, unsigned capacity) {
    if (!object || !out || !size) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    size_t length = strlen(c->hostname);
    *size = (unsigned)length;
    if (capacity <= length) { pthread_mutex_unlock(&c->lock); return DM_SSL_FAIL; }
    dm_guest_write_prepare(out, length + 1);
    memcpy(out, c->hostname, length + 1);
    pthread_mutex_unlock(&c->lock);
    return 0;
}

uint32_t dm_ssl_set_value(void *object, int property, unsigned value) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (property == DM_SSL_IO_MODE && (value == 1 || value == 2)) c->io_mode = value;
    else if (property == DM_SSL_VERIFY_OPTIONS && !c->handshaking && (value & 3) == 3 && !(value & ~7u)) c->verify_options = value;
    else if (property == DM_SSL_SESSION_CACHE && !c->handshaking && value <= 2) c->session_cache = value;
    else if (property == DM_SSL_IO_TIMEOUT && value) c->timeout = value;
    else result = conn_error(c, DM_SSL_FAIL);
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_get_value(void *object, int property, unsigned *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    switch (property) {
        case DM_SSL_IO_MODE: *out = c->io_mode; break;
        case DM_SSL_VERIFY_OPTIONS: *out = c->verify_options; break;
        case DM_SSL_SESSION_CACHE: *out = c->session_cache; break;
        case DM_SSL_IO_TIMEOUT: *out = c->timeout; break;
        default: result = DM_SSL_FAIL;
    }
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_set_option(void *object, int option, unsigned value) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    value &= 1;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (option == 0 && atomic_load(&c->descriptor) < 0) atomic_store(&c->do_not_close, value != 0);
    else if (option == 1) c->certificate_chain = value;
    else if (option == 2 && !value) { /* Verification stays enabled. */ }
    else if (option == 3 && !c->handshaking) c->enable_alpn = value;
    else result = DM_SSL_FAIL;
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_get_option(void *object, void *out, int option) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint8_t value = 0;
    switch (option) {
        case 0: value = atomic_load(&c->do_not_close) ? 1 : 0; break;
        case 1: value = c->certificate_chain ? 1 : 0; break;
        case 2: value = 0; break;
        case 3: value = c->enable_alpn ? 1 : 0; break;
        default: pthread_mutex_unlock(&c->lock); return DM_SSL_FAIL;
    }
    memcpy(out, &value, 1);
    pthread_mutex_unlock(&c->lock);
    return 0;
}

static int is_ip_literal(const char *host) {
    struct in_addr v4;
    struct in6_addr v6;
    return inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1;
}

static uint32_t prepare(ssl_conn_t *c) {
    if (atomic_load(&c->closed)) return conn_error(c, DM_SSL_BAD_SOCKET);
    if (c->rejected) return conn_error(c, DM_SSL_FAIL);
    if (atomic_load(&c->descriptor) < 0) return conn_error(c, DM_SSL_NO_SOCKET);
    if (!c->hostname[0]) return conn_error(c, DM_SSL_FAIL);
    if (c->tls) return 0;
    // Auto defaults to TLS 1.2 (no silent downgrade to deprecated TLS 1.0/1.1). Explicit version bits select the
    // requested range, capped at TLS 1.2 as upstream.
    int minv = TLS1_2_VERSION, maxv = TLS1_2_VERSION;
    unsigned v = c->context->version;
    if (!(v & 1)) {
        minv = (v & 8) ? TLS1_VERSION : (v & 16) ? TLS1_1_VERSION : TLS1_2_VERSION;
        maxv = (v & (32 | 64)) ? TLS1_2_VERSION : (v & 16) ? TLS1_1_VERSION : TLS1_VERSION;
    }
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return conn_error(c, DM_SSL_FAIL);
    SSL_CTX_set_min_proto_version(ctx, minv);
    SSL_CTX_set_max_proto_version(ctx, maxv);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_default_verify_paths(ctx);
    dm_host_mutex_lock(&c->context->lock);
    for (int i = 0; i < c->context->nanchors; i++) X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), c->context->anchors[i]);
    pthread_mutex_unlock(&c->context->lock);
    if (c->session_cache == 0) SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    else if (c->session_cache != 2) SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
    SSL *tls = SSL_new(ctx);
    if (!tls) { SSL_CTX_free(ctx); return conn_error(c, DM_SSL_FAIL); }
    SSL_set_fd(tls, atomic_load(&c->descriptor));
    if (!is_ip_literal(c->hostname)) {
        SSL_set_tlsext_host_name(tls, c->hostname);
        SSL_set1_host(tls, c->hostname);
    } else {
        X509_VERIFY_PARAM *param = SSL_get0_param(tls);
        X509_VERIFY_PARAM_set1_ip_asc(param, c->hostname);
    }
    if (c->enable_alpn && c->nalpn) {
        // The guest's list is already in TLS wire format (length-prefixed): rebuild it from the parsed names.
        uint8_t wire[4096]; unsigned n = 0;
        for (unsigned i = 0; i < c->nalpn && n < sizeof wire - 255; i++) { size_t l = strlen(c->alpn[i]); wire[n++] = (uint8_t)l; memcpy(wire + n, c->alpn[i], l); n += (unsigned)l; }
        SSL_set_alpn_protos(tls, wire, n);
    }
    c->ctx = ctx;
    c->tls = tls;
    c->handshaking = 1;
    c->wanted = POLLIN;
    return conn_error(c, 0);
}

static uint32_t handshake_locked(ssl_conn_t *c) {
    if (c->established) return 0;
    uint32_t result = prepare(c);
    if (result) return result;
    uint64_t deadline = clock_ms() + c->timeout;
    for (;;) {
        if (atomic_load(&c->closed)) return conn_error(c, DM_SSL_BAD_SOCKET);
        ERR_clear_error();
        int r = SSL_do_handshake(c->tls);
        if (r == 1) { c->verified = 1; c->established = 1; return conn_error(c, 0); }
        int err = SSL_get_error(c->tls, r);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            if (SSL_get_verify_result(c->tls) != X509_V_OK) {   // a verification failure, as upstream's rejected state
                c->rejected = 1;
                atomic_store(&c->verify_error, DM_SSL_FAIL);
            }
            return conn_error(c, DM_SSL_FAIL);
        }
        if (c->io_mode == 2) return conn_error(c, DM_SSL_WOULD_BLOCK);
        c->wanted = err == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN;
        result = wait_socket(c, c->wanted, deadline);
        if (result) return result;
    }
}

uint32_t dm_ssl_handshake(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = handshake_locked(c);
    pthread_mutex_unlock(&c->lock);
    return result;
}

static int peer_cert_ders(ssl_conn_t *c, uint8_t ***out_ders, unsigned **out_lens, unsigned *out_count) {
    if (!c->tls) return 0;
    STACK_OF(X509) *chain = SSL_get_peer_cert_chain(c->tls);
    if (!chain || sk_X509_num(chain) <= 0) return 0;
    unsigned count = (unsigned)sk_X509_num(chain);
    if (!c->certificate_chain && count > 1) count = 1;
    uint8_t **ders = calloc(count, sizeof *ders);
    unsigned *lens = calloc(count, sizeof *lens);
    if (!ders || !lens) { free(ders); free(lens); return 0; }
    for (unsigned i = 0; i < count; i++) {
        int len = i2d_X509(sk_X509_value(chain, (int)i), NULL);
        if (len <= 0) continue;
        ders[i] = malloc(len);
        const unsigned char *p = ders[i];
        unsigned char *q = ders[i];
        i2d_X509(sk_X509_value(chain, (int)i), &q);
        (void)p;
        lens[i] = (unsigned)len;
    }
    *out_ders = ders; *out_lens = lens; *out_count = count;
    return 1;
}
static void free_ders(uint8_t **ders, unsigned *lens, unsigned count) {
    for (unsigned i = 0; i < count; i++) { free(ders[i]); }
    free(ders); free(lens);
}

static uint32_t copy_certificates(ssl_conn_t *c, unsigned *size, unsigned *count, void *buffer, unsigned capacity) {
    uint8_t **ders = NULL; unsigned *lens = NULL, n = 0;
    if (!peer_cert_ders(c, &ders, &lens, &n) || !n) { free_ders(ders, lens, n); return DM_SSL_FAIL; }
    size_t needed = c->certificate_chain ? 16 + 8 * n : 0;
    for (unsigned i = 0; i < n; i++) needed += lens[i];
    if (needed > UINT32_MAX) { free_ders(ders, lens, n); return DM_SSL_FAIL; }
    *size = (unsigned)needed;
    *count = n;
    if (!buffer || capacity < needed) { free_ders(ders, lens, n); return DM_SSL_FAIL; }
    dm_guest_write_prepare(buffer, needed);
    if (!c->certificate_chain) {
        memcpy(buffer, ders[0], needed);
    } else {
        uint64_t magic = 0x4e4d684374726543ull;   // "CertChMN"
        uint32_t total = n;
        memset(buffer, 0, 16);
        memcpy(buffer, &magic, 8);
        memcpy((char *)buffer + 8, &total, 4);
        size_t offset = 16 + 8 * n;
        for (unsigned i = 0; i < n; i++) {
            uint32_t entry[2] = {lens[i], (uint32_t)offset};
            memcpy((char *)buffer + 16 + i * 8, entry, 8);
            memcpy((char *)buffer + offset, ders[i], lens[i]);
            offset += lens[i];
        }
    }
    free_ders(ders, lens, n);
    return 0;
}

uint32_t dm_ssl_handshake_certs(void *object, unsigned *size, unsigned *count, void *buffer, unsigned capacity, bool registered_buffer) {
    if (!object) return DM_SSL_BAD_POINTER;
    unsigned ignored_size = 0, ignored_count = 0;
    if (!size) size = &ignored_size;
    if (!count) count = &ignored_count;
    *size = *count = 0;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = handshake_locked(c);
    void *output = registered_buffer ? c->certificate_buffer : buffer;
    unsigned available = registered_buffer ? c->certificate_capacity : capacity;
    if (!result && output && available) result = copy_certificates(c, size, count, output, available);
    pthread_mutex_unlock(&c->lock);
    return conn_error(c, result);
}

uint32_t dm_ssl_set_cert_buffer(void *object, void *buffer, unsigned capacity) {
    if (!object || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    c->certificate_buffer = buffer;
    c->certificate_capacity = capacity;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

uint32_t dm_ssl_needed_cert_size(void *object, unsigned *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    *out = 0;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    unsigned count = 0;
    dm_host_mutex_lock(&c->lock);
    copy_certificates(c, out, &count, NULL, 0);
    pthread_mutex_unlock(&c->lock);
    return *out ? 0 : DM_SSL_FAIL;
}

uint32_t dm_ssl_cipher_info(void *object, void *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result;
    if (!c->established) {
        result = conn_error(c, DM_SSL_FAIL);
    } else {
        struct { char cipher[64], protocol[8]; } info = {0};
        snprintf(info.cipher, sizeof info.cipher, "0x%04x", (unsigned)SSL_CIPHER_get_id(SSL_get_current_cipher(c->tls)) & 0xffff);
        int ver = SSL_version(c->tls);
        snprintf(info.protocol, sizeof info.protocol, "%s", ver == TLS1_2_VERSION ? "TLSv1.2" : ver == TLS1_1_VERSION ? "TLSv1.1" : "TLSv1.0");
        dm_guest_write_prepare(out, sizeof info);
        memcpy(out, &info, sizeof info);
        result = conn_error(c, 0);
    }
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_read(void *object, void *buffer, int *out, unsigned capacity, bool peek) {
    if (!object || !out || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    *out = 0;
    if (capacity > INT_MAX) return DM_SSL_FAIL;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = !c->established ? DM_SSL_FAIL : 0;
    if (!result && c->lookahead_len) {
        size_t n = c->lookahead_len < capacity ? c->lookahead_len : capacity;
        if (n) {
            dm_guest_write_prepare(buffer, n);
            memcpy(buffer, c->lookahead, n);
        }
        *out = (int)n;
        if (!peek && n) {
            memmove(c->lookahead, c->lookahead + n, c->lookahead_len - n);
            c->lookahead_len -= n;
        }
    } else if (!result && capacity) {
        unsigned request = peek ? (capacity < 16384u ? capacity : 16384u) : capacity;   // A peek may return one record; never allocate an arbitrarily large capacity.
        uint8_t *temporary = peek ? malloc(request) : NULL;
        if (peek && !temporary) { pthread_mutex_unlock(&c->lock); return conn_error(c, DM_SSL_FAIL); }
        void *destination = peek ? temporary : buffer;
        uint64_t deadline = clock_ms() + c->timeout;
        for (;;) {
            if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
            if (!peek) dm_guest_write_prepare(buffer, request);
            ERR_clear_error();
            int n = peek ? SSL_peek(c->tls, destination, (int)request) : SSL_read(c->tls, destination, (int)request);
            int err = SSL_get_error(c->tls, n);
            if (n > 0 || err == SSL_ERROR_ZERO_RETURN) {
                *out = n > 0 ? n : 0;
                if (peek && n > 0) {
                    if (c->lookahead_len + (size_t)n > c->lookahead_cap) {
                        size_t cap = c->lookahead_len + (size_t)n;
                        uint8_t *grown = realloc(c->lookahead, cap);
                        if (!grown) { free(temporary); result = DM_SSL_FAIL; break; }
                        c->lookahead = grown; c->lookahead_cap = cap;
                    }
                    memcpy(c->lookahead + c->lookahead_len, destination, n);
                    c->lookahead_len += (size_t)n;
                    dm_guest_write_prepare(buffer, n);
                    memcpy(buffer, destination, n);
                }
                break;
            }
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) { result = DM_SSL_FAIL; break; }
            if (c->io_mode == 2) { result = DM_SSL_WOULD_BLOCK; break; }
            c->wanted = err == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN;
            result = wait_socket(c, c->wanted, deadline);
            if (result) break;
        }
        free(temporary);
    }
    conn_error(c, result);
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_write(void *object, const void *buffer, int *out, unsigned size) {
    if (!object || !out || (!buffer && size)) return DM_SSL_BAD_POINTER;
    *out = 0;
    if (size > INT_MAX) return DM_SSL_FAIL;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = !c->established ? DM_SSL_FAIL : 0;
    uint64_t deadline = clock_ms() + c->timeout;
    if (!result && c->pending_len && (size < c->pending_len || !buffer || memcmp(buffer, c->pending_write, c->pending_len))) result = DM_SSL_FAIL;
    while (!result && size) {
        if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
        // OpenSSL resumes a partially sent record when SSL_write is retried with the same buffer (upstream keeps
        // that record in pendingWrite and flushes it the same way), so plaintext is never sent twice.
        int flushing = c->pending_len != 0;
        unsigned request = flushing ? c->pending_len : (size < 16384u ? size : 16384u);
        const void *data = flushing ? c->pending_write : buffer;
        ERR_clear_error();
        int n = SSL_write(c->tls, data, (int)request);
        int err = SSL_get_error(c->tls, n);
        if (n > 0 && (unsigned)n <= request) {
            *out += n;
            if (!flushing) {
                if ((unsigned)n < request) {   // accepted part of this record: keep the rest pending for the retry
                    c->pending_write = malloc(request - (unsigned)n);
                    if (!c->pending_write) { result = DM_SSL_FAIL; break; }
                    memcpy(c->pending_write, (const char *)buffer + n, request - (unsigned)n);
                    c->pending_len = request - (unsigned)n;
                    if (c->pending_len) { /* guest retries with the buffer advanced by *out; pending is its prefix check */ }
                }
                break;
            }
            if ((unsigned)n == c->pending_len) { free(c->pending_write); c->pending_write = NULL; c->pending_len = 0; break; }
            memmove(c->pending_write, c->pending_write + n, c->pending_len - (unsigned)n);
            c->pending_len -= (unsigned)n;
            continue;
        }
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) { free(c->pending_write); c->pending_write = NULL; c->pending_len = 0; result = DM_SSL_FAIL; break; }
        if (!flushing) {
            c->pending_write = malloc(request);
            if (!c->pending_write) { result = DM_SSL_FAIL; break; }
            memcpy(c->pending_write, buffer, request);
            c->pending_len = request;
        }
        if (c->io_mode == 2) { result = DM_SSL_WOULD_BLOCK; break; }
        c->wanted = err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
        result = wait_socket(c, c->wanted, deadline);
    }
    conn_error(c, result);
    pthread_mutex_unlock(&c->lock);
    return result;
}

uint32_t dm_ssl_pending(void *object, int *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    *out = 0;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    int pending = c->tls ? SSL_pending(c->tls) : 0;
    *out = pending < 0 ? 0 : pending + (int)c->lookahead_len;
    pthread_mutex_unlock(&c->lock);
    return conn_error(c, 0);
}

uint32_t dm_ssl_poll(void *object, unsigned *out, const unsigned *events, unsigned timeout_ms) {
    if (!object || !out || !events) return DM_SSL_BAD_POINTER;
    *out = 0;
    unsigned requested = *events;
    if (requested & ~7u) return DM_SSL_FAIL;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (atomic_load(&c->descriptor) < 0) { pthread_mutex_unlock(&c->lock); return conn_error(c, DM_SSL_NO_SOCKET); }
    size_t pending = c->tls ? (size_t)SSL_pending(c->tls) : 0;
    if ((requested & 1) && (pending || c->lookahead_len)) *out |= 1;
    uint64_t deadline = clock_ms() + timeout_ms;
    uint32_t result = 0;
    for (;;) {
        if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
        uint64_t now = clock_ms(), remaining = deadline > now ? deadline - now : 0;
        int ms = *out ? 0 : (int)(remaining < 100 ? remaining : 100);
        struct pollfd p = {.fd = atomic_load(&c->descriptor), .events = (short)(((requested & 1) ? POLLIN : 0) | ((requested & 2) ? POLLOUT : 0))};
        dm_thread_native_wait(1);
        int n = poll(&p, 1, ms), e = errno;
        dm_thread_native_wait(0);
        if (n < 0 && e == EINTR) continue;
        if (n < 0) { result = DM_SSL_BAD_SOCKET; break; }
        if ((requested & 1) && (p.revents & (POLLIN | POLLHUP))) *out |= 1;
        if ((requested & 2) && (p.revents & POLLOUT)) *out |= 2;
        if (p.revents & (POLLERR | POLLNVAL)) *out |= 4;
        if (*out || clock_ms() >= deadline) break;
    }
    pthread_mutex_unlock(&c->lock);
    return conn_error(c, result);
}

uint32_t dm_ssl_last_error(void *object, uint32_t *out, bool verify) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    *out = verify ? atomic_exchange(&c->verify_error, 0) : atomic_load(&c->last_error);
    return 0;
}

uint32_t dm_ssl_set_alpn(void *object, const uint8_t *data, unsigned size) {
    if (!object || !data) return DM_SSL_BAD_POINTER;
    if (size < 2 || size > 4096) return DM_SSL_FAIL;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    char **protocols = NULL;
    unsigned count = 0;
    for (unsigned pos = 0; pos < size;) {
        unsigned n = data[pos++];
        if (!n || n > size - pos) { for (unsigned i = 0; i < count; i++) free(protocols[i]); free(protocols); return DM_SSL_FAIL; }
        char *proto = malloc(n + 1);
        if (!proto) { for (unsigned i = 0; i < count; i++) free(protocols[i]); free(protocols); return DM_SSL_FAIL; }
        memcpy(proto, data + pos, n); proto[n] = 0;
        protocols = realloc(protocols, (count + 1) * sizeof *protocols);
        protocols[count++] = proto;
        pos += n;
    }
    dm_host_mutex_lock(&c->lock);
    if (c->handshaking || atomic_load(&c->descriptor) < 0) {
        pthread_mutex_unlock(&c->lock);
        for (unsigned i = 0; i < count; i++) free(protocols[i]);
        free(protocols);
        return DM_SSL_FAIL;
    }
    for (unsigned i = 0; i < c->nalpn; i++) free(c->alpn[i]);
    free(c->alpn);
    c->alpn = protocols;
    c->nalpn = count;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

uint32_t dm_ssl_get_alpn(void *object, unsigned *state, uint8_t *buffer, unsigned *size, unsigned capacity) {
    if (!object || !state || !size || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    *state = *size = 0;
    ssl_conn_t *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (c->tls) {
        const unsigned char *selected = NULL; unsigned selected_len = 0;
        SSL_get0_alpn_selected(c->tls, &selected, &selected_len);
        if (selected && selected_len) {
            *size = selected_len;
            *state = 1;
            if (capacity < selected_len || !buffer) result = DM_SSL_FAIL;
            else { dm_guest_write_prepare(buffer, selected_len); memcpy(buffer, selected, selected_len); }
        }
    }
    pthread_mutex_unlock(&c->lock);
    return conn_error(c, result);
}

uint32_t dm_ssl_cert_detail(void *out, const void *buffer, unsigned index) {
    if (!out || !buffer) return DM_SSL_BAD_POINTER;
    uint64_t magic;
    uint32_t count;
    memcpy(&magic, buffer, 8);
    memcpy(&count, (const char *)buffer + 8, 4);
    if (magic != 0x4e4d684374726543ull || index >= count || count > 64) return DM_SSL_FAIL;
    uint32_t entry[2];
    memcpy(entry, (const char *)buffer + 16 + index * 8, 8);
    if (entry[1] < 16 + count * 8 || entry[1] > UINT32_MAX - entry[0]) return DM_SSL_FAIL;
    struct { uint32_t size, pad; const void *data; } detail = {entry[0], 0, (const char *)buffer + entry[1]};
    dm_guest_write_prepare(out, sizeof detail);
    memcpy(out, &detail, sizeof detail);
    return 0;
}
