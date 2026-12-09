#include "bs.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <stddef.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ---------- OpenSSL 3 ABI Constants & Lazy Loader ---------- */

#define BS_OPENSSL_INIT_NO_LOAD_CRYPTO_STRINGS 0x1ULL
#define BS_OPENSSL_INIT_NO_LOAD_CONFIG         0x80ULL
#define BS_OPENSSL_INIT_NO_LOAD_SSL_STRINGS    0x100000ULL
#define BS_SSL_MODE_ENABLE_PARTIAL_WRITE       1L
#define BS_SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER 2L
#define BS_TLS1_2_VERSION                      0x303L
#define HTTP_POOL_IDLE_TTL_MS                  90000ULL
#define HTTP_MAX_BODY_BYTES                    (16U * 1024U * 1024U)
#define HTTP_MAX_HEADER_BYTES                  (64U * 1024U)
enum {
    BS_SSL_CTRL_MODE = 33, BS_SSL_CTRL_SET_TLSEXT_HOSTNAME = 55, BS_SSL_CTRL_SET_MIN_PROTO_VERSION = 123,
    BS_TLSEXT_NAMETYPE_host_name = 0, BS_SSL_VERIFY_NONE = 0, BS_SSL_VERIFY_PEER = 1,
    BS_SSL_ERROR_WANT_READ = 2, BS_SSL_ERROR_WANT_WRITE = 3, BS_SSL_ERROR_ZERO_RETURN = 6,
    HTTP_POOL_MAX = 8, HTTP_MAX_REDIRECTS = 5, HTTP_DEFAULT_TIMEOUT_MS = 30000, HTTP_SSE_POLL_STEP_MS = 50
};

typedef struct BsTlsCtx BsTlsCtx;
typedef struct BsTlsConn BsTlsConn;
struct BsTlsCtx { void *ctx; };
struct BsTlsConn { void *ssl; int fd; };

typedef struct {
    void *crypto_handle, *ssl_handle;
    int (*OPENSSL_init_ssl)(uint64_t opts, const void *settings);
    const void *(*TLS_client_method)(void), *(*TLS_server_method)(void);
    void *(*SSL_CTX_new)(const void *meth), *(*SSL_new)(void *ctx), *(*SSL_get0_param)(void *ssl);
    void *(*SSL_get_peer_cert)(const void *ssl), *(*BIO_new_mem_buf)(const void *buf, int len);
    void *(*PEM_read_bio_X509)(void *bp, void **x, void *cb, void *u);
    void *(*PEM_read_bio_PrivateKey)(void *bp, void **x, void *cb, void *u);
    void (*SSL_CTX_free)(void *ctx), (*SSL_CTX_set_verify)(void *ctx, int mode, void *cb);
    void (*SSL_free)(void *ssl), (*X509_free)(void *x), (*EVP_PKEY_free)(void *pkey);
    long (*SSL_CTX_ctrl)(void *ctx, int cmd, long larg, void *parg);
    long (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx), (*SSL_CTX_check_private_key)(const void *ctx);
    int (*SSL_CTX_use_certificate)(void *ctx, void *x), (*SSL_CTX_use_PrivateKey)(void *ctx, void *pkey);
    int (*SSL_set_fd)(void *ssl, int fd), (*SSL_set1_host)(void *ssl, const char *hostname);
    int (*X509_VERIFY_PARAM_set1_ip_asc)(void *param, const char *ipasc);
    int (*SSL_connect)(void *ssl), (*SSL_accept)(void *ssl), (*SSL_shutdown)(void *ssl);
    int (*SSL_read)(void *ssl, void *buf, int num), (*SSL_write)(void *ssl, const void *buf, int num);
    int (*SSL_get_error)(const void *ssl, int ret), (*SSL_pending)(const void *ssl);
    int (*i2d_X509)(void *x, unsigned char **out), (*BIO_free)(void *a);
} OpenSslApi;

static pthread_mutex_t g_tls_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_tls_state = 0; /* 0 = unloaded, 1 = ready, -1 = unavailable */
static OpenSslApi g_ssl;
static void *g_client_ctx_verify = NULL, *g_client_ctx_pinned = NULL;

#define SSL_SYM(f) { offsetof(OpenSslApi, f), #f, false }
#define CRY_SYM(f) { offsetof(OpenSslApi, f), #f, true }

static bool try_open_ssl_pair(const char *crypto_path, const char *ssl_path) {
    static const struct { size_t off; const char *name; bool crypto; } syms[] = {
        SSL_SYM(OPENSSL_init_ssl), SSL_SYM(TLS_client_method), SSL_SYM(TLS_server_method), SSL_SYM(SSL_CTX_new),
        SSL_SYM(SSL_CTX_free), SSL_SYM(SSL_CTX_ctrl), SSL_SYM(SSL_CTX_set_default_verify_paths),
        SSL_SYM(SSL_CTX_set_verify), SSL_SYM(SSL_CTX_use_certificate), SSL_SYM(SSL_CTX_use_PrivateKey),
        SSL_SYM(SSL_CTX_check_private_key), SSL_SYM(SSL_new), SSL_SYM(SSL_free), SSL_SYM(SSL_set_fd),
        SSL_SYM(SSL_ctrl), SSL_SYM(SSL_set1_host), SSL_SYM(SSL_connect), SSL_SYM(SSL_accept), SSL_SYM(SSL_read),
        SSL_SYM(SSL_write), SSL_SYM(SSL_shutdown), SSL_SYM(SSL_get_error), SSL_SYM(SSL_pending),
        CRY_SYM(i2d_X509), CRY_SYM(X509_free), CRY_SYM(BIO_new_mem_buf), CRY_SYM(BIO_free),
        CRY_SYM(PEM_read_bio_X509), CRY_SYM(PEM_read_bio_PrivateKey), CRY_SYM(EVP_PKEY_free),
    };
    void *ch = dlopen(crypto_path, RTLD_LAZY | RTLD_LOCAL);
    void *sh = ch ? dlopen(ssl_path, RTLD_LAZY | RTLD_LOCAL) : NULL;
    if (!sh) { if (ch) dlclose(ch); return false; }

    OpenSslApi api = { .crypto_handle = ch, .ssl_handle = sh };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        void *sym = dlsym(syms[i].crypto ? ch : sh, syms[i].name);
        if (!sym) { dlclose(sh); dlclose(ch); return false; }
        memcpy((char *)&api + syms[i].off, &sym, sizeof(sym));
    }
    void *peer_fn = dlsym(sh, "SSL_get1_peer_certificate"), *p = NULL;
    if (!peer_fn) peer_fn = dlsym(sh, "SSL_get_peer_certificate");
    if (!peer_fn) { dlclose(sh); dlclose(ch); return false; }
    memcpy(&api.SSL_get_peer_cert, &peer_fn, sizeof(peer_fn));
    if ((p = dlsym(sh, "SSL_get0_param"))) memcpy(&api.SSL_get0_param, &p, sizeof(p));
    if ((p = dlsym(ch, "X509_VERIFY_PARAM_set1_ip_asc"))) memcpy(&api.X509_VERIFY_PARAM_set1_ip_asc, &p, sizeof(p));
    g_ssl = api;
    return true;
}

static void *new_ssl_ctx(const void *meth) {
    void *ctx = meth ? g_ssl.SSL_CTX_new(meth) : NULL;
    if (!ctx) return NULL;
    g_ssl.SSL_CTX_ctrl(ctx, BS_SSL_CTRL_SET_MIN_PROTO_VERSION, BS_TLS1_2_VERSION, NULL);
    g_ssl.SSL_CTX_ctrl(ctx, BS_SSL_CTRL_MODE, BS_SSL_MODE_ENABLE_PARTIAL_WRITE | BS_SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, NULL);
    return ctx;
}

static bool tls_ensure_loaded(void) {
    pthread_mutex_lock(&g_tls_mu);
    if (g_tls_state == 0) {
        static const struct { const char *crypto, *ssl; } pairs[] = {
#if defined(__APPLE__)
            { "/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib", "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib" },
            { "/opt/homebrew/opt/openssl/lib/libcrypto.dylib", "/opt/homebrew/opt/openssl/lib/libssl.dylib" },
            { "/usr/local/opt/openssl@3/lib/libcrypto.3.dylib", "/usr/local/opt/openssl@3/lib/libssl.3.dylib" },
            { "libcrypto.3.dylib", "libssl.3.dylib" }, { "libcrypto.dylib", "libssl.dylib" }
#else
            { "libcrypto.so.3", "libssl.so.3" }, { "libcrypto.so", "libssl.so" }
#endif
        };
        bool loaded = false;
        for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]) && !loaded; i++)
            loaded = try_open_ssl_pair(pairs[i].crypto, pairs[i].ssl);
        if (loaded) {
            g_ssl.OPENSSL_init_ssl(BS_OPENSSL_INIT_NO_LOAD_CONFIG | BS_OPENSSL_INIT_NO_LOAD_CRYPTO_STRINGS | BS_OPENSSL_INIT_NO_LOAD_SSL_STRINGS, NULL);
            g_client_ctx_verify = new_ssl_ctx(g_ssl.TLS_client_method());
            g_client_ctx_pinned = new_ssl_ctx(g_ssl.TLS_client_method());
            if (g_client_ctx_verify && g_client_ctx_pinned) {
                g_ssl.SSL_CTX_set_default_verify_paths(g_client_ctx_verify);
                g_ssl.SSL_CTX_set_verify(g_client_ctx_verify, BS_SSL_VERIFY_PEER, NULL);
                g_ssl.SSL_CTX_set_verify(g_client_ctx_pinned, BS_SSL_VERIFY_NONE, NULL);
                g_tls_state = 1;
            } else {
                if (g_client_ctx_verify) g_ssl.SSL_CTX_free(g_client_ctx_verify);
                if (g_client_ctx_pinned) g_ssl.SSL_CTX_free(g_client_ctx_pinned);
                g_client_ctx_verify = g_client_ctx_pinned = NULL;
                dlclose(g_ssl.ssl_handle); dlclose(g_ssl.crypto_handle);
                memset(&g_ssl, 0, sizeof(g_ssl));
            }
        }
        if (g_tls_state == 0) g_tls_state = -1;
    }
    bool ready = (g_tls_state == 1);
    pthread_mutex_unlock(&g_tls_mu);
    return ready;
}

bool tls_available(void) { return tls_ensure_loaded(); }
bool bs_tls_available(void) { return tls_ensure_loaded(); }

/* ---------- X.509 Fingerprinting & Non-Blocking Poll I/O ---------- */

static int x509_sha256_hex(void *x509, char out_fp[65]) {
    int der_len = x509 ? g_ssl.i2d_X509(x509, NULL) : 0;
    unsigned char *der = (der_len > 0 && out_fp) ? malloc((size_t)der_len) : NULL;
    if (!der) return -1;
    unsigned char *p = der;
    int rc = (g_ssl.i2d_X509(x509, &p) == der_len) ? 0 : -1;
    if (rc == 0) sha256_hex(der, (size_t)der_len, out_fp);
    free(der);
    return rc;
}
static bool normalize_pin_hex(const char *pin, char out[65]) {
    if (!pin || !pin[0]) { out[0] = '\0'; return true; }
    size_t n = 0;
    for (; *pin; pin++) {
        if (*pin == ':') continue;
        if (!isxdigit((unsigned char)*pin) || n >= 64) return false;
        out[n++] = (char)tolower((unsigned char)*pin);
    }
    out[64] = '\0';
    return n == 64;
}
static bool is_ip_literal(const char *host) {
    struct in_addr v4; struct in6_addr v6;
    return host && host[0] && (inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1);
}
static int set_fd_nonblocking(int fd) {
    int fl = fcntl(fd, F_GETFL, 0), fd_fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0 || (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)) return -1;
    if (fd_fl >= 0 && !(fd_fl & FD_CLOEXEC)) (void)fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC);
    return 0;
}
static int remaining_ms(uint64_t dl, bool has_dl) {
    if (!has_dl) return -1;
    uint64_t now = now_ms();
    return (now >= dl) ? 0 : (dl - now > (uint64_t)INT_MAX) ? INT_MAX : (int)(dl - now);
}

static int poll_fd_dl(int fd, short events, uint64_t dl, bool has_dl, volatile sig_atomic_t *cancel) {
    for (;;) {
        if (cancel && *cancel) return -2;
        int wait_ms = remaining_ms(dl, has_dl);
        if (has_dl && wait_ms == 0) return -1;
        if (cancel && (wait_ms < 0 || wait_ms > HTTP_SSE_POLL_STEP_MS)) wait_ms = HTTP_SSE_POLL_STEP_MS;
        struct pollfd pfd = { fd, events, 0 };
        int rc = poll(&pfd, 1, wait_ms);
        if (rc > 0) return (pfd.revents & POLLNVAL) ? -1 : 1;
        if (rc < 0 && errno != EINTR) return -1;
    }
}
static int ssl_wait_io(void *ssl, int fd, int ssl_rc, uint64_t dl, bool has_dl, volatile sig_atomic_t *cancel) {
    int err = g_ssl.SSL_get_error(ssl, ssl_rc);
    if (err == BS_SSL_ERROR_ZERO_RETURN) return 0;
    short ev = (err == BS_SSL_ERROR_WANT_READ) ? POLLIN : (err == BS_SSL_ERROR_WANT_WRITE) ? POLLOUT : 0;
    if (!ev) return -1;
    int prc = poll_fd_dl(fd, ev, dl, has_dl, cancel);
    return (prc > 0) ? 1 : prc;
}
static bool ssl_handshake(void *ssl, int fd, int timeout_ms, bool is_server) {
    bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_ms() + (uint64_t)timeout_ms) : 0;
    for (;;) {
        int rc = is_server ? g_ssl.SSL_accept(ssl) : g_ssl.SSL_connect(ssl);
        if (rc == 1) return true;
        if (ssl_wait_io(ssl, fd, rc, dl, has_dl, NULL) <= 0) return false;
    }
}

static int io_write_all(int fd, void *ssl, const void *buf, size_t len, int timeout_ms) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_ms() + (uint64_t)timeout_ms) : 0;
    while (sent < len) {
        size_t rem = len - sent;
        ssize_t rc = ssl ? (ssize_t)g_ssl.SSL_write(ssl, p + sent, (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem)
                         : send(fd, p + sent, rem, MSG_NOSIGNAL);
        if (rc > 0) { sent += (size_t)rc; continue; }
        if (!ssl && rc < 0 && errno == EINTR) continue;
        if (!ssl && !(rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) return -1;
        if ((ssl ? ssl_wait_io(ssl, fd, (int)rc, dl, has_dl, NULL)
                 : poll_fd_dl(fd, POLLOUT, dl, has_dl, NULL)) <= 0) return -1;
    }
    return 0;
}

static ssize_t io_read_some(int fd, void *ssl, void *buf, size_t cap, int timeout_ms, volatile sig_atomic_t *cancel) {
    if (cap == 0) return 0;
    bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_ms() + (uint64_t)timeout_ms) : 0;
    int n = (cap > (size_t)INT_MAX) ? INT_MAX : (int)cap;
    for (;;) {
        if (cancel && *cancel) return -2;
        ssize_t rc = ssl ? (ssize_t)g_ssl.SSL_read(ssl, buf, n) : recv(fd, buf, cap, 0);
        if (ssl ? (rc > 0) : (rc >= 0)) return rc;
        if (!ssl && errno == EINTR) continue;
        if (!ssl && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        if (timeout_ms == 0) {
            if (ssl) {
                int err = g_ssl.SSL_get_error(ssl, (int)rc);
                if (err == BS_SSL_ERROR_ZERO_RETURN) return 0;
                if (err == BS_SSL_ERROR_WANT_READ || err == BS_SSL_ERROR_WANT_WRITE) { errno = EAGAIN; return -1; }
                if (errno == 0 || errno == EAGAIN || errno == EWOULDBLOCK) errno = EIO;
            } else if (errno == EWOULDBLOCK) {
                errno = EAGAIN;
            }
            return -1;
        }
        int w = ssl ? ssl_wait_io(ssl, fd, (int)rc, dl, has_dl, cancel) : poll_fd_dl(fd, POLLIN, dl, has_dl, cancel);
        if (w <= 0) return (ssize_t)w;
    }
}

/* ---------- Server TLS Helper APIs (for peerd.c) ---------- */

static void *bio_read_pem(const char *pem, bool is_key) {
    void *bio = g_ssl.BIO_new_mem_buf(pem, (int)strlen(pem));
    void *obj = !bio ? NULL : is_key ? g_ssl.PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL)
                                     : g_ssl.PEM_read_bio_X509(bio, NULL, NULL, NULL);
    if (bio) g_ssl.BIO_free(bio);
    return obj;
}

int bs_tls_cert_fingerprint_pem(const char *cert_pem, char out_fp[65]) {
    if (!cert_pem || !out_fp || !tls_ensure_loaded()) return -1;
    void *x509 = bio_read_pem(cert_pem, false);
    if (!x509) return -1;
    int rc = x509_sha256_hex(x509, out_fp);
    g_ssl.X509_free(x509);
    return rc;
}

BsTlsCtx *bs_tls_server_ctx_new(const char *cert_pem, const char *key_pem) {
    if (!cert_pem || !key_pem || !tls_ensure_loaded()) return NULL;
    void *ctx = new_ssl_ctx(g_ssl.TLS_server_method());
    if (!ctx) return NULL;
    void *x509 = bio_read_pem(cert_pem, false), *pkey = bio_read_pem(key_pem, true);
    bool ok = x509 && pkey && g_ssl.SSL_CTX_use_certificate(ctx, x509) == 1 &&
              g_ssl.SSL_CTX_use_PrivateKey(ctx, pkey) == 1 && g_ssl.SSL_CTX_check_private_key(ctx) == 1;
    if (x509) g_ssl.X509_free(x509);
    if (pkey) g_ssl.EVP_PKEY_free(pkey);
    BsTlsCtx *wrap = ok ? malloc(sizeof(*wrap)) : NULL;
    if (!wrap) { g_ssl.SSL_CTX_free(ctx); return NULL; }
    wrap->ctx = ctx;
    return wrap;
}
void bs_tls_server_ctx_free(BsTlsCtx *ctx) {
    if (!ctx) return;
    if (ctx->ctx && g_tls_state == 1) g_ssl.SSL_CTX_free(ctx->ctx);
    free(ctx);
}
BsTlsConn *bs_tls_server_conn_new(BsTlsCtx *ctx, int fd) {
    if (!ctx || !ctx->ctx || fd < 0 || g_tls_state != 1 || set_fd_nonblocking(fd) != 0) return NULL;
    void *ssl = g_ssl.SSL_new(ctx->ctx);
    BsTlsConn *conn = (ssl && g_ssl.SSL_set_fd(ssl, fd) == 1) ? malloc(sizeof(*conn)) : NULL;
    if (!conn) { if (ssl) g_ssl.SSL_free(ssl); return NULL; }
    *conn = (BsTlsConn){ .ssl = ssl, .fd = fd };
    return conn;
}
int bs_tls_accept_step(BsTlsConn *conn) {
    if (!conn || !conn->ssl || g_tls_state != 1) return -1;
    int rc = g_ssl.SSL_accept(conn->ssl);
    if (rc == 1) return 1;
    int err = g_ssl.SSL_get_error(conn->ssl, rc);
    if (err == BS_SSL_ERROR_WANT_READ || err == BS_SSL_ERROR_WANT_WRITE) return 0;
    return -1;
}
BsTlsConn *bs_tls_server_accept(BsTlsCtx *ctx, int fd, int timeout_ms) {
    BsTlsConn *conn = bs_tls_server_conn_new(ctx, fd);
    if (!conn) return NULL;
    if (!ssl_handshake(conn->ssl, fd, timeout_ms, true)) {
        g_ssl.SSL_free(conn->ssl);
        free(conn);
        return NULL;
    }
    return conn;
}
ssize_t bs_tls_read(BsTlsConn *conn, void *buf, size_t len, int timeout_ms) {
    return (conn && conn->ssl && buf && len > 0 && g_tls_state == 1)
         ? io_read_some(conn->fd, conn->ssl, buf, len, timeout_ms, NULL) : -1;
}
ssize_t bs_tls_write(BsTlsConn *conn, const void *buf, size_t len, int timeout_ms) {
    return (conn && conn->ssl && (buf || len == 0) && g_tls_state == 1 &&
            io_write_all(conn->fd, conn->ssl, buf, len, timeout_ms) == 0) ? (ssize_t)len : -1;
}
int bs_tls_pending(BsTlsConn *conn) { return (conn && conn->ssl && g_tls_state == 1) ? g_ssl.SSL_pending(conn->ssl) : 0; }
void bs_tls_free(BsTlsConn *conn) {
    if (!conn) return;
    if (conn->ssl && g_tls_state == 1) { g_ssl.SSL_shutdown(conn->ssl); g_ssl.SSL_free(conn->ssl); }
    free(conn);
}

/* ---------- URL Parsing & Redirect Resolution ---------- */

typedef struct { bool is_https; char host[256], host_header[272], path[2048]; uint16_t port; } ParsedUrl;

static int parse_url(const char *url, ParsedUrl *out) {
    if (!url || !out) return -1;
    *out = (ParsedUrl){0};
    const char *p = NULL;
    if (strncasecmp(url, "https://", 8) == 0) { out->is_https = true; out->port = 443; p = url + 8; }
    else if (strncasecmp(url, "http://", 7) == 0) { out->port = 80; p = url + 7; }
    else return -1;

    const char *path_end = p + strcspn(p, "#"), *auth_end = p + strcspn(p, "/?#");
    const char *at = memchr(p, '@', (size_t)(auth_end - p));
    const char *hs = at ? (at + 1) : p, *pcolon = NULL;
    if (hs >= auth_end) return -1;

    bool is_ipv6 = (*hs == '[');
    if (is_ipv6) {
        const char *rb = memchr(hs + 1, ']', (size_t)(auth_end - (hs + 1)));
        if (!rb || rb == hs + 1 || (size_t)(rb - hs - 1) >= sizeof(out->host)) return -1;
        memcpy(out->host, hs + 1, (size_t)(rb - hs - 1));
        if (rb + 1 < auth_end) { if (rb[1] != ':') return -1; pcolon = rb + 1; }
    } else {
        pcolon = memchr(hs, ':', (size_t)(auth_end - hs));
        size_t hlen = pcolon ? (size_t)(pcolon - hs) : (size_t)(auth_end - hs);
        if (hlen == 0 || hlen >= sizeof(out->host)) return -1;
        memcpy(out->host, hs, hlen);
    }

    if (pcolon) {
        if (pcolon + 1 >= auth_end) return -1;
        unsigned long pv = 0;
        for (const char *c = pcolon + 1; c < auth_end; c++)
            if (!isdigit((unsigned char)*c) || (pv = pv * 10 + (unsigned long)(*c - '0')) > 65535UL) return -1;
        if (pv == 0) return -1;
        out->port = (uint16_t)pv;
    }

    if (out->port != (out->is_https ? 443 : 80))
        snprintf(out->host_header, sizeof(out->host_header), is_ipv6 ? "[%s]:%u" : "%s:%u", out->host, (unsigned)out->port);
    else
        snprintf(out->host_header, sizeof(out->host_header), is_ipv6 ? "[%s]" : "%s", out->host);

    size_t plen = (size_t)(path_end - auth_end);
    if (plen == 0) {
        strcpy(out->path, "/");
    } else {
        size_t need_slash = (*auth_end == '?') ? 1 : 0;
        if (need_slash + plen >= sizeof(out->path)) return -1;
        if (need_slash) out->path[0] = '/';
        memcpy(out->path + need_slash, auth_end, plen);
    }
    return 0;
}

static int resolve_redirect_url(const ParsedUrl *cur, const char *loc, Buf *out) {
    if (!cur || !loc || !loc[0] || !out) return -1;
    buf_clear(out);
    if (strncasecmp(loc, "http://", 7) == 0 || strncasecmp(loc, "https://", 8) == 0) { buf_puts(out, loc); return 0; }
    const char *scheme = cur->is_https ? "https" : "http";
    if (strncmp(loc, "//", 2) == 0) { buf_printf(out, "%s:%s", scheme, loc); return 0; }
    if (loc[0] == '/') { buf_printf(out, "%s://%s%s", scheme, cur->host_header, loc); return 0; }

    const char *q = strchr(cur->path, '?');
    size_t plen = q ? (size_t)(q - cur->path) : strlen(cur->path);
    buf_printf(out, "%s://%s", scheme, cur->host_header);
    if (loc[0] != '?') {
        size_t dir_len = 1;
        for (size_t i = plen; i > 0; i--) if (cur->path[i - 1] == '/') { dir_len = i; break; }
        plen = dir_len;
    }
    buf_push(out, cur->path, plen);
    buf_puts(out, loc);
    return 0;
}

/* ---------- Keep-Alive Pool & Client Connection ---------- */

typedef struct { int fd; void *ssl; bool from_pool, keep_alive; char key[512]; } HttpConn;
typedef struct { bool in_use; int fd; void *ssl; char key[512]; uint64_t last_used_ms; } PoolSlot;

static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static PoolSlot g_pool[HTTP_POOL_MAX];

static void close_raw_conn(int fd, void *ssl) {
    if (ssl && g_tls_state == 1) g_ssl.SSL_free(ssl);
    if (fd >= 0) close(fd);
}
static void conn_close(HttpConn *c) {
    if (!c) return;
    close_raw_conn(c->fd, c->ssl);
    c->fd = -1; c->ssl = NULL; c->keep_alive = false;
}
static void pool_sweep_locked(uint64_t now, bool all) {
    for (size_t i = 0; i < HTTP_POOL_MAX; i++) {
        if (g_pool[i].in_use && (all || now - g_pool[i].last_used_ms > HTTP_POOL_IDLE_TTL_MS)) {
            close_raw_conn(g_pool[i].fd, g_pool[i].ssl);
            g_pool[i].in_use = false; g_pool[i].fd = -1; g_pool[i].ssl = NULL;
        }
    }
}

static bool pool_acquire(const char *key, HttpConn *out) {
    *out = (HttpConn){ .fd = -1 };
    uint64_t now = now_ms();
    for (;;) {
        int fd = -1; void *ssl = NULL;
        pthread_mutex_lock(&g_pool_mu);
        pool_sweep_locked(now, false);
        for (size_t i = 0; i < HTTP_POOL_MAX; i++) {
            if (g_pool[i].in_use && strcmp(g_pool[i].key, key) == 0) {
                fd = g_pool[i].fd; ssl = g_pool[i].ssl;
                g_pool[i].in_use = false; g_pool[i].fd = -1; g_pool[i].ssl = NULL; break;
            }
        }
        pthread_mutex_unlock(&g_pool_mu);
        if (fd < 0) return false;
        struct pollfd pfd = { fd, POLLIN, 0 };
        if (poll(&pfd, 1, 0) == 0) {
            *out = (HttpConn){ .fd = fd, .ssl = ssl, .from_pool = true, .keep_alive = true };
            snprintf(out->key, sizeof(out->key), "%s", key);
            return true;
        }
        close_raw_conn(fd, ssl);
    }
}

static void pool_release(HttpConn *c) {
    if (!c || c->fd < 0) return;
    if (!c->keep_alive || !c->key[0]) { conn_close(c); return; }
    uint64_t now = now_ms();
    pthread_mutex_lock(&g_pool_mu);
    pool_sweep_locked(now, false);
    size_t slot = HTTP_POOL_MAX, oldest = 0;
    for (size_t i = 0; i < HTTP_POOL_MAX; i++) {
        if (!g_pool[i].in_use) { slot = i; break; }
        if (g_pool[i].last_used_ms < g_pool[oldest].last_used_ms) oldest = i;
    }
    if (slot == HTTP_POOL_MAX) { close_raw_conn(g_pool[oldest].fd, g_pool[oldest].ssl); slot = oldest; }
    g_pool[slot] = (PoolSlot){ .in_use = true, .fd = c->fd, .ssl = c->ssl, .last_used_ms = now };
    snprintf(g_pool[slot].key, sizeof(g_pool[slot].key), "%s", c->key);
    pthread_mutex_unlock(&g_pool_mu);
    c->fd = -1; c->ssl = NULL;
}

void http_pool_clear(void) {
    pthread_mutex_lock(&g_pool_mu); pool_sweep_locked(0, true); pthread_mutex_unlock(&g_pool_mu);
}

static int tcp_connect_host(const char *host, uint16_t port, int timeout_ms) {
    char pstr[8];
    snprintf(pstr, sizeof(pstr), "%u", (unsigned)port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) return -1;

    uint64_t dl = now_ms() + (uint64_t)((timeout_ms > 0) ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS);
    int out_fd = -1;
    for (struct addrinfo *rp = res; rp && out_fd < 0 && remaining_ms(dl, true) > 0; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol), one = 1, err = 0;
        socklen_t slen = sizeof(err);
        if (fd < 0) continue;
        if (set_fd_nonblocking(fd) == 0) {
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
            (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0 ||
                (errno == EINPROGRESS && poll_fd_dl(fd, POLLOUT, dl, true, NULL) > 0 &&
                 getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &slen) == 0 && err == 0)) {
                out_fd = fd; continue;
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    return out_fd;
}

static int conn_open(const ParsedUrl *u, const char *pin_norm, int timeout_ms, HttpConn *out) {
    char key[512];
    snprintf(key, sizeof(key), "%s:%s:%u:%s", u->is_https ? "https" : "http", u->host, (unsigned)u->port, pin_norm);
    if (pool_acquire(key, out)) return 0;
    if (u->is_https && !tls_ensure_loaded()) return -1;

    int fd = tcp_connect_host(u->host, u->port, timeout_ms);
    if (fd < 0) return -1;

    void *ssl = NULL;
    if (u->is_https) {
        bool has_pin = (pin_norm[0] != '\0'), ip_lit = is_ip_literal(u->host), tls_ok = true;
        ssl = g_ssl.SSL_new(has_pin ? g_client_ctx_pinned : g_client_ctx_verify);
        if (!ssl || g_ssl.SSL_set_fd(ssl, fd) != 1) tls_ok = false;
        if (tls_ok && !ip_lit)
            g_ssl.SSL_ctrl(ssl, BS_SSL_CTRL_SET_TLSEXT_HOSTNAME, BS_TLSEXT_NAMETYPE_host_name, (void *)u->host);
        if (tls_ok && !has_pin) {
            void *param = (ip_lit && g_ssl.SSL_get0_param && g_ssl.X509_VERIFY_PARAM_set1_ip_asc)
                        ? g_ssl.SSL_get0_param(ssl) : NULL;
            tls_ok = param ? (g_ssl.X509_VERIFY_PARAM_set1_ip_asc(param, u->host) == 1)
                           : (!ip_lit && g_ssl.SSL_set1_host(ssl, u->host) == 1);
        }
        if (tls_ok) tls_ok = ssl_handshake(ssl, fd, (timeout_ms > 0) ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS, false);
        if (tls_ok && has_pin) {
            void *cert = g_ssl.SSL_get_peer_cert(ssl);
            char got_fp[65];
            int fprc = cert ? x509_sha256_hex(cert, got_fp) : -1;
            if (cert) g_ssl.X509_free(cert);
            tls_ok = (fprc == 0 && ct_eq(got_fp, pin_norm));
        }
        if (!tls_ok) { close_raw_conn(fd, ssl); return -1; }
    }
    *out = (HttpConn){ .fd = fd, .ssl = ssl, .keep_alive = true };
    snprintf(out->key, sizeof(out->key), "%s", key);
    return 0;
}

/* ---------- HTTP/1.1 Framing & Streaming ---------- */

typedef struct {
    int status;
    bool has_content_length, is_chunked, conn_close;
    uint64_t content_length;
    char *content_type, *location;
} ParsedHead;

static void parsed_head_free(ParsedHead *h) {
    if (!h) return;
    free(h->content_type); free(h->location); memset(h, 0, sizeof(*h));
}
static void rx_consume(Buf *rx, size_t n) {
    if (n >= rx->len) { rx->len = 0; if (rx->data) rx->data[0] = '\0'; return; }
    memmove(rx->data, rx->data + n, rx->len - n);
    rx->len -= n; rx->data[rx->len] = '\0';
}

#define HDR_IS(p, nl, lit) ((nl) == sizeof(lit) - 1 && strncasecmp((p), (lit), sizeof(lit) - 1) == 0)

static int parse_http_head_block(const char *block, size_t len, ParsedHead *out) {
    memset(out, 0, sizeof(*out));
    const char *p = block, *end = block + len, *eol = memchr(p, '\n', len);
    size_t ll = eol ? (size_t)(eol - p) : len;
    if (ll > 0 && p[ll - 1] == '\r') ll--;
    if (ll < 12 || strncasecmp(p, "HTTP/1.", 7) != 0) return -1;
    if (p[7] == '0') out->conn_close = true;

    const char *sp = memchr(p, ' ', ll);
    if (!sp || (size_t)(p + ll - sp) < 4 ||
        !isdigit((unsigned char)sp[1]) || !isdigit((unsigned char)sp[2]) || !isdigit((unsigned char)sp[3])) return -1;
    out->status = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + (sp[3] - '0');

    for (p = eol ? (eol + 1) : end; p < end; p = eol ? (eol + 1) : end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        ll = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        const char *col = memchr(p, ':', ll);
        if (!col) continue;
        size_t nl = (size_t)(col - p), vl = ll - nl - 1;
        const char *val = col + 1;
        while (vl > 0 && (*val == ' ' || *val == '\t')) { val++; vl--; }
        while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) vl--;

        char vbuf[512];
        size_t cn = (vl < sizeof(vbuf) - 1) ? vl : sizeof(vbuf) - 1;
        memcpy(vbuf, val, cn); vbuf[cn] = '\0';

        if (HDR_IS(p, nl, "Content-Length")) {
            uint64_t cl = 0; bool ok = (vl > 0);
            for (size_t i = 0; i < vl && ok; i++)
                if (!isdigit((unsigned char)val[i]) || cl > (UINT64_MAX - 9) / 10) ok = false;
                else cl = cl * 10 + (uint64_t)(val[i] - '0');
            if (ok) { out->has_content_length = true; out->content_length = cl; }
        } else if (HDR_IS(p, nl, "Transfer-Encoding")) {
            if (strcasestr(vbuf, "chunked")) out->is_chunked = true;
        } else if (HDR_IS(p, nl, "Connection")) {
            if (strcasestr(vbuf, "close")) out->conn_close = true;
            else if (strcasestr(vbuf, "keep-alive")) out->conn_close = false;
        } else if (HDR_IS(p, nl, "Content-Type") || HDR_IS(p, nl, "Location")) {
            char **dst = HDR_IS(p, nl, "Location") ? &out->location : &out->content_type;
            free(*dst);
            if ((*dst = malloc(vl + 1))) { memcpy(*dst, val, vl); (*dst)[vl] = '\0'; }
        }
    }
    if (out->is_chunked) { out->has_content_length = false; out->content_length = 0; }
    return 0;
}

static ssize_t rx_read_until(HttpConn *c, Buf *rx, size_t max_len, int timeout_ms,
                             volatile sig_atomic_t *cancel, bool blank_line, size_t *sep_len) {
    char tmp[8192];
    for (;;) {
        if (blank_line) {
            for (size_t i = 0; i + 1 < rx->len; i++) {
                if (i + 3 < rx->len && memcmp(rx->data + i, "\r\n\r\n", 4) == 0) { *sep_len = 4; return (ssize_t)i; }
                if (rx->data[i] == '\n' && rx->data[i + 1] == '\n') { *sep_len = 2; return (ssize_t)i; }
            }
        } else {
            const char *nl = rx->len ? memchr(rx->data, '\n', rx->len) : NULL;
            if (nl) { *sep_len = 1; return (ssize_t)(nl - rx->data); }
        }
        if (rx->len >= max_len) return -1;
        ssize_t n = io_read_some(c->fd, c->ssl, tmp, sizeof(tmp), timeout_ms, cancel);
        if (n <= 0) return (n == -2) ? -2 : -1;
        buf_push(rx, tmp, (size_t)n);
    }
}

static int http_read_headers(HttpConn *c, Buf *rx, int timeout_ms, volatile sig_atomic_t *cancel, ParsedHead *out) {
    for (;;) {
        size_t sep = 0;
        ssize_t hend = rx_read_until(c, rx, HTTP_MAX_HEADER_BYTES, timeout_ms, cancel, true, &sep);
        if (hend < 0) return (int)hend;
        if (parse_http_head_block(rx->data, (size_t)hend, out) != 0) return -1;
        rx_consume(rx, (size_t)hend + sep);
        if (out->status < 100 || out->status >= 200 || out->status == 101) return 0;
        parsed_head_free(out);
    }
}

static int stream_body_bytes(HttpConn *c, Buf *rx, uint64_t rem, bool until_eof, int timeout_ms,
                             volatile sig_atomic_t *cancel, http_chunk_cb cb, void *ctx) {
    char tmp[16384];
    while (until_eof || rem > 0) {
        if (rx->len > 0) {
            size_t take = (!until_eof && rem < (uint64_t)rx->len) ? (size_t)rem : rx->len;
            int crc = cb(rx->data, take, ctx);
            rx_consume(rx, take);
            if (!until_eof) rem -= take;
            if (crc != 0) return crc;
            continue;
        }
        size_t want = (!until_eof && rem < sizeof(tmp)) ? (size_t)rem : sizeof(tmp);
        ssize_t n = io_read_some(c->fd, c->ssl, tmp, want, timeout_ms, cancel);
        if (n == 0 && until_eof) return 0;
        if (n <= 0) return (n == -2) ? -2 : -1;
        if (!until_eof) rem -= (uint64_t)n;
        int crc = cb(tmp, (size_t)n, ctx);
        if (crc != 0) return crc;
    }
    return 0;
}

static int stream_chunked_body(HttpConn *c, Buf *rx, int timeout_ms,
                               volatile sig_atomic_t *cancel, http_chunk_cb cb, void *ctx) {
    for (;;) {
        size_t sep = 0;
        ssize_t ll = rx_read_until(c, rx, 4096, timeout_ms, cancel, false, &sep);
        if (ll < 0) return (int)ll;
        size_t slen = (ll > 0 && rx->data[ll - 1] == '\r') ? (size_t)ll - 1 : (size_t)ll;
        const char *semi = memchr(rx->data, ';', slen);
        if (semi) slen = (size_t)(semi - rx->data);
        while (slen > 0 && (rx->data[slen - 1] == ' ' || rx->data[slen - 1] == '\t')) slen--;
        if (slen == 0) return -1;

        uint64_t chunk_rem = 0;
        for (size_t i = 0; i < slen; i++) {
            char ch = rx->data[i];
            uint64_t d = (ch >= '0' && ch <= '9') ? (uint64_t)(ch - '0') :
                         (ch >= 'a' && ch <= 'f') ? (uint64_t)(ch - 'a' + 10) :
                         (ch >= 'A' && ch <= 'F') ? (uint64_t)(ch - 'A' + 10) : 16;
            if (d >= 16 || chunk_rem > (UINT64_MAX - d) / 16) return -1;
            chunk_rem = chunk_rem * 16 + d;
        }
        rx_consume(rx, (size_t)ll + 1);
        if (chunk_rem == 0) {
            for (;;) {
                ssize_t tl = rx_read_until(c, rx, HTTP_MAX_HEADER_BYTES, timeout_ms, cancel, false, &sep);
                if (tl < 0) return (int)tl;
                bool blank = (tl == 0 || (tl == 1 && rx->data[0] == '\r'));
                rx_consume(rx, (size_t)tl + 1);
                if (blank) return 0;
            }
        }
        int drc = stream_body_bytes(c, rx, chunk_rem, false, timeout_ms, cancel, cb, ctx);
        if (drc != 0) return drc;
        ssize_t crlf_l = rx_read_until(c, rx, 16, timeout_ms, cancel, false, &sep);
        if (crlf_l < 0 || crlf_l > 1 || (crlf_l == 1 && rx->data[0] != '\r')) return -1;
        rx_consume(rx, (size_t)crlf_l + 1);
    }
}
static int http_read_chunked_or_len(HttpConn *c, const ParsedHead *head, const char *method,
                                    Buf *rx, int timeout_ms, volatile sig_atomic_t *cancel,
                                    http_chunk_cb cb, void *ctx) {
    if (strcasecmp(method, "HEAD") == 0 || head->status == 204 || head->status == 304) return 0;
    if (head->is_chunked) return stream_chunked_body(c, rx, timeout_ms, cancel, cb, ctx);
    if (!head->has_content_length) c->keep_alive = false;
    return stream_body_bytes(c, rx, head->content_length, !head->has_content_length, timeout_ms, cancel, cb, ctx);
}

/* ---------- Shared Redirect & Roundtrip Driver ---------- */

typedef struct { Buf *buf; size_t max_bytes; } BufSinkCtx;
typedef struct { HttpConn conn; Buf rx; ParsedHead head; char method[32]; } HttpXfer;

static int buf_sink_cb(const char *data, size_t len, void *ctx) {
    BufSinkCtx *s = (BufSinkCtx *)ctx;
    if (s->buf) {
        if (s->buf->len + len > s->max_bytes) return -1;
        buf_push(s->buf, data, len);
    }
    return 0;
}
static void http_xfer_end(HttpXfer *x, bool release) {
    if (release) pool_release(&x->conn); else conn_close(&x->conn);
    buf_free(&x->rx); parsed_head_free(&x->head);
}

static void build_http_request(const ParsedUrl *u, const char *method, const HttpHeader *headers,
                               size_t n_headers, const void *body, size_t body_len,
                               bool strip_auth, bool strip_ct, Buf *out) {
    bool has_ua = false, has_acc = false, has_conn = false;
    buf_clear(out);
    buf_printf(out, "%s %s HTTP/1.1\r\nHost: %s\r\n", method, u->path, u->host_header);
    for (size_t i = 0; i < n_headers; i++) {
        const char *hn = headers[i].name, *hv = headers[i].value;
        if (!hn || !hv) continue;
        if (strcasecmp(hn, "User-Agent") == 0) has_ua = true;
        else if (strcasecmp(hn, "Accept") == 0) has_acc = true;
        else if (strcasecmp(hn, "Connection") == 0) has_conn = true;
        if (strcasecmp(hn, "Host") == 0 || strcasecmp(hn, "Content-Length") == 0 ||
            (strip_auth && (strcasecmp(hn, "Authorization") == 0 ||
                            strcasecmp(hn, "x-api-key") == 0 ||
                            strcasecmp(hn, "x-goog-api-key") == 0)) ||
            (strip_ct && strcasecmp(hn, "Content-Type") == 0)) continue;
        buf_printf(out, "%s: %s\r\n", hn, hv);
    }
    if (!has_ua) buf_printf(out, "User-Agent: %s/%s\r\n", BS_COMMAND, BS_VERSION);
    if (!has_acc) buf_puts(out, "Accept: */*\r\n");
    if (!has_conn) buf_puts(out, "Connection: keep-alive\r\n");
    if (body_len > 0 || strcasecmp(method, "POST") == 0 ||
        strcasecmp(method, "PUT") == 0 || strcasecmp(method, "PATCH") == 0)
        buf_printf(out, "Content-Length: %zu\r\n", body_len);
    buf_puts(out, "\r\n");
    if (body && body_len > 0) buf_push(out, body, body_len);
}

static int http_open_and_send(const char *method, const char *url, const HttpHeader *headers,
                              size_t n_headers, const void *body, size_t body_len,
                              const char *pin_norm, int timeout_ms,
                              volatile sig_atomic_t *cancel, HttpXfer *x) {
    *x = (HttpXfer){ .conn.fd = -1 };
    buf_init(&x->rx);
    Buf cur_url, req;
    buf_init(&cur_url); buf_init(&req);
    buf_puts(&cur_url, url);
    snprintf(x->method, sizeof(x->method), "%s", method);
    char init_host[256] = "";
    const void *cur_body = body; size_t cur_blen = body_len; bool strip_ct = false; int res = -1;

    for (int redir = 0; redir <= HTTP_MAX_REDIRECTS; redir++) {
        ParsedUrl u;
        if (parse_url(cur_url.data, &u) != 0 || (!u.is_https && pin_norm[0] != '\0')) break;
        if (redir == 0) memcpy(init_host, u.host, sizeof(init_host));
        build_http_request(&u, x->method, headers, n_headers, cur_body, cur_blen,
                           strcasecmp(u.host, init_host) != 0, strip_ct, &req);
        int rrc = -1;
        for (int attempt = 0; attempt < 2; attempt++) {
            if (conn_open(&u, pin_norm, timeout_ms, &x->conn) != 0) break;
            bool pooled = x->conn.from_pool;
            if (io_write_all(x->conn.fd, x->conn.ssl, req.data, req.len, timeout_ms) == 0) {
                buf_clear(&x->rx);
                int hrc = http_read_headers(&x->conn, &x->rx, timeout_ms, cancel, &x->head);
                if (hrc == 0) { if (x->head.conn_close) x->conn.keep_alive = false; rrc = 0; break; }
                if (hrc == -2) { conn_close(&x->conn); rrc = -2; break; }
            }
            conn_close(&x->conn);
            if (!pooled) break;
        }
        if (rrc != 0) break;

        int st = x->head.status;
        if ((st == 301 || st == 302 || st == 303 || st == 307 || st == 308) &&
            x->head.location && redir < HTTP_MAX_REDIRECTS) {
            BufSinkCtx drain = { NULL, HTTP_MAX_BODY_BYTES };
            int drc = http_read_chunked_or_len(&x->conn, &x->head, x->method, &x->rx, timeout_ms, cancel, buf_sink_cb, &drain);
            if (drc == 0) pool_release(&x->conn); else conn_close(&x->conn);
            Buf next_url; buf_init(&next_url);
            int urc = resolve_redirect_url(&u, x->head.location, &next_url);
            parsed_head_free(&x->head);
            if (urc != 0) { buf_free(&next_url); break; }
            buf_free(&cur_url); cur_url = next_url;
            if ((st == 301 || st == 302 || st == 303) &&
                (strcasecmp(x->method, "POST") == 0 || (st == 303 && strcasecmp(x->method, "GET") != 0 && strcasecmp(x->method, "HEAD") != 0))) {
                snprintf(x->method, sizeof(x->method), "GET");
                cur_body = NULL; cur_blen = 0; strip_ct = true;
            }
            continue;
        }
        res = 0; break;
    }
    buf_free(&req); buf_free(&cur_url);
    return res;
}

/* ---------- Public HTTP APIs ---------- */

void http_response_free(HttpResponse *r) {
    if (!r) return;
    free(r->content_type); free(r->location);
    r->content_type = r->location = NULL; buf_free(&r->body); r->status = 0;
}

int http_request(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                 const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms, HttpResponse *out) {
    if (!method || !url || !out) return -1;
    *out = (HttpResponse){0}; buf_init(&out->body);
    char pin_norm[65];
    if (!normalize_pin_hex(pin_fp_hex, pin_norm)) return -1;

    int eff_to = (timeout_ms > 0) ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS, rc = -1;
    HttpXfer x; bool ok = false;
    if (http_open_and_send(method, url, headers, n_headers, body, body_len, pin_norm, eff_to, NULL, &x) == 0) {
        BufSinkCtx sink = { &out->body, HTTP_MAX_BODY_BYTES };
        ok = !(x.head.has_content_length && x.head.content_length > HTTP_MAX_BODY_BYTES) &&
             http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, eff_to, NULL, buf_sink_cb, &sink) == 0;
        if (ok) {
            out->status = x.head.status;
            out->content_type = x.head.content_type; out->location = x.head.location;
            x.head.content_type = x.head.location = NULL; rc = 0;
        } else { http_response_free(out); buf_init(&out->body); }
    }
    http_xfer_end(&x, ok);
    return rc;
}

typedef struct { Buf line, event_name, data_buf; bool has_data; http_sse_cb cb; void *ctx; } SseParser;
static int sse_dispatch_block(SseParser *p) {
    if (!p->has_data && p->event_name.len == 0) return 0;
    int rc = p->cb(p->event_name.len ? p->event_name.data : "",
                   p->data_buf.len ? p->data_buf.data : "", p->data_buf.len, p->ctx);
    buf_clear(&p->event_name); buf_clear(&p->data_buf); p->has_data = false;
    return (rc > 0) ? 1 : (rc < 0) ? -1 : 0;
}
static int sse_process_line(SseParser *p, const char *line, size_t len) {
    if (len > 0 && line[len - 1] == '\r') len--;
    if (len == 0) return sse_dispatch_block(p);
    if (line[0] == ':') return 0;
    bool is_data = (len >= 5 && strncmp(line, "data:", 5) == 0);
    bool is_ev = !is_data && (len >= 6 && strncmp(line, "event:", 6) == 0);
    if (!is_data && !is_ev) return 0;
    size_t klen = is_data ? 5 : 6, vl = len - klen;
    const char *val = line + klen;
    if (vl > 0 && val[0] == ' ') { val++; vl--; }
    if (is_ev) { buf_clear(&p->event_name); buf_push(&p->event_name, val, vl); return 0; }
    bool prev = p->has_data;
    if (prev) buf_push_c(&p->data_buf, '\n');
    buf_push(&p->data_buf, val, vl); p->has_data = true;
    return (!prev && vl == 6 && memcmp(val, "[DONE]", 6) == 0) ? sse_dispatch_block(p) : 0;
}
static int sse_chunk_cb(const char *data, size_t len, void *ctx) {
    SseParser *p = (SseParser *)ctx;
    buf_push(&p->line, data, len);
    size_t start = 0;
    for (size_t i = 0; i < p->line.len; i++) {
        if (p->line.data[i] == '\n') {
            int rc = sse_process_line(p, p->line.data + start, i - start);
            start = i + 1;
            if (rc != 0) { rx_consume(&p->line, start); return rc; }
        }
    }
    if (start > 0) rx_consume(&p->line, start);
    return 0;
}

int http_stream_sse(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                    const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms,
                    volatile sig_atomic_t *cancel, int *out_status, Buf *out_err_body,
                    http_sse_cb cb, void *ctx) {
    if (out_status) *out_status = 0;
    if (out_err_body) buf_clear(out_err_body);
    char pin_norm[65];
    if (!method || !url || !cb || !normalize_pin_hex(pin_fp_hex, pin_norm)) return -1;

    HttpXfer x; int final_rc = -1; bool rel = false;
    if (http_open_and_send(method, url, headers, n_headers, body, body_len, pin_norm, timeout_ms, cancel, &x) == 0) {
        if (out_status) *out_status = x.head.status;
        if (x.head.status < 200 || x.head.status >= 300) {
            BufSinkCtx esink = { out_err_body, HTTP_MAX_BODY_BYTES };
            rel = (http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, timeout_ms, cancel, buf_sink_cb, &esink) == 0);
            final_rc = 0;
        } else {
            SseParser parser = { .cb = cb, .ctx = ctx };
            buf_init(&parser.line); buf_init(&parser.event_name); buf_init(&parser.data_buf);
            int src = http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, timeout_ms, cancel, sse_chunk_cb, &parser);
            if (src == 0) {
                if (parser.line.len > 0) (void)sse_process_line(&parser, parser.line.data, parser.line.len);
                (void)sse_dispatch_block(&parser);
                rel = true; final_rc = 0;
            } else if (src == 1) final_rc = 0;
            buf_free(&parser.line); buf_free(&parser.event_name); buf_free(&parser.data_buf);
        }
    }
    http_xfer_end(&x, rel);
    return final_rc;
}

typedef struct { int fd; uint64_t total; } FileSinkCtx;
static int file_sink_cb(const char *data, size_t len, void *ctx) {
    FileSinkCtx *s = (FileSinkCtx *)ctx;
    for (size_t off = 0; off < len; ) {
        ssize_t w = write(s->fd, data + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        off += (size_t)w; s->total += (uint64_t)w;
    }
    return 0;
}

int http_download_file(const char *url, const HttpHeader *headers, size_t n_headers,
                       const char *dest_path, int timeout_ms, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!url || !dest_path || !dest_path[0]) return -1;

    const char *slash = strrchr(dest_path, '/');
    char dir[PATH_MAX], tmp_path[PATH_MAX];
    if (slash && slash > dest_path) {
        size_t dlen = (size_t)(slash - dest_path);
        if (dlen >= sizeof(dir)) return -1;
        memcpy(dir, dest_path, dlen); dir[dlen] = '\0';
        if (ensure_dir_p(dir, 0755) != 0) return -1;
    }
    int pn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%llu", dest_path, (int)getpid(), (unsigned long long)now_ms());
    if (pn < 0 || (size_t)pn >= sizeof(tmp_path)) return -1;

    int eff_to = (timeout_ms > 0) ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS, final_rc = -1;
    HttpXfer x; bool rel = false;
    if (http_open_and_send("GET", url, headers, n_headers, NULL, 0, "", eff_to, NULL, &x) == 0) {
        int fd = (x.head.status >= 200 && x.head.status < 300) ? open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
        if (fd >= 0) {
            FileSinkCtx fsink = { fd, 0 };
            int brc = http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, eff_to, NULL, file_sink_cb, &fsink);
            if (close(fd) == 0 && brc == 0 && rename(tmp_path, dest_path) == 0) {
                if (out_bytes) *out_bytes = fsink.total;
                rel = true; final_rc = 0;
            } else unlink(tmp_path);
        }
    }
    http_xfer_end(&x, rel);
    return final_rc;
}
