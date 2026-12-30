#include "bs_agent.h"
#include <arpa/inet.h>
#include <dlfcn.h>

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
enum { BS_SSL_CTRL_MODE=33, BS_SSL_CTRL_SET_TLSEXT_HOSTNAME=55, BS_SSL_CTRL_SET_MIN_PROTO_VERSION=123,
       BS_TLSEXT_NAMETYPE_host_name=0, BS_SSL_VERIFY_NONE=0, BS_SSL_VERIFY_PEER=1,
       BS_SSL_ERROR_WANT_READ=2, BS_SSL_ERROR_WANT_WRITE=3, BS_SSL_ERROR_ZERO_RETURN=6, HTTP_POOL_MAX=16, HTTP_SSE_POLL_STEP_MS=10 };

struct BsTlsCtx { void *ctx; };
struct BsTlsConn { void *ssl; int fd; };
typedef struct {
    void *crypto_handle, *ssl_handle;
    int (*OPENSSL_init_ssl)(uint64_t opts, const void *settings);
    const void *(*TLS_client_method)(void), *(*TLS_server_method)(void);
    void *(*SSL_CTX_new)(const void *meth), *(*SSL_new)(void *ctx), *(*SSL_get0_param)(void *ssl), *(*SSL_get_peer_cert)(const void *ssl);
    void *(*BIO_new_mem_buf)(const void *buf, int len), *(*PEM_read_bio_X509)(void *bp, void **x, void *cb, void *u), *(*PEM_read_bio_PrivateKey)(void *bp, void **x, void *cb, void *u);
    void (*SSL_CTX_free)(void *ctx), (*SSL_CTX_set_verify)(void *ctx, int mode, void *cb), (*SSL_free)(void *ssl), (*X509_free)(void *x), (*EVP_PKEY_free)(void *pkey);
    long (*SSL_CTX_ctrl)(void *ctx, int cmd, long larg, void *parg), (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx), (*SSL_CTX_check_private_key)(const void *ctx), (*SSL_CTX_use_certificate)(void *ctx, void *x), (*SSL_CTX_use_PrivateKey)(void *ctx, void *pkey);
    int (*SSL_set_fd)(void *ssl, int fd), (*SSL_set1_host)(void *ssl, const char *hostname), (*X509_VERIFY_PARAM_set1_ip_asc)(void *param, const char *ipasc);
    int (*SSL_connect)(void *ssl), (*SSL_accept)(void *ssl), (*SSL_shutdown)(void *ssl), (*SSL_read)(void *ssl, void *buf, int num), (*SSL_write)(void *ssl, const void *buf, int num);
    int (*SSL_get_error)(const void *ssl, int ret), (*SSL_pending)(const void *ssl), (*i2d_X509)(void *x, unsigned char **out), (*BIO_free)(void *a);
} OpenSslApi;
static pthread_mutex_t g_tls_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_tls_state = 0; static OpenSslApi g_ssl;
static void *g_client_ctx_verify = NULL, *g_client_ctx_pinned = NULL;
#define SSL_SYM(f) { offsetof(OpenSslApi, f), #f, false }
#define CRY_SYM(f) { offsetof(OpenSslApi, f), #f, true }

static bool try_open_ssl_pair(const char *crypto_path, const char *ssl_path) {
    static const struct { size_t off; const char *name; bool crypto; } syms[] = {
        SSL_SYM(OPENSSL_init_ssl), SSL_SYM(TLS_client_method), SSL_SYM(TLS_server_method), SSL_SYM(SSL_CTX_new),
        SSL_SYM(SSL_CTX_free), SSL_SYM(SSL_CTX_ctrl), SSL_SYM(SSL_CTX_set_default_verify_paths), SSL_SYM(SSL_CTX_set_verify),
        SSL_SYM(SSL_CTX_use_certificate), SSL_SYM(SSL_CTX_use_PrivateKey), SSL_SYM(SSL_CTX_check_private_key), SSL_SYM(SSL_new),
        SSL_SYM(SSL_free), SSL_SYM(SSL_set_fd), SSL_SYM(SSL_ctrl), SSL_SYM(SSL_set1_host), SSL_SYM(SSL_connect), SSL_SYM(SSL_accept),
        SSL_SYM(SSL_read), SSL_SYM(SSL_write), SSL_SYM(SSL_shutdown), SSL_SYM(SSL_get_error), SSL_SYM(SSL_pending),
        CRY_SYM(i2d_X509), CRY_SYM(X509_free), CRY_SYM(BIO_new_mem_buf), CRY_SYM(BIO_free),
        CRY_SYM(PEM_read_bio_X509), CRY_SYM(PEM_read_bio_PrivateKey), CRY_SYM(EVP_PKEY_free),
    };
    void *ch = dlopen(crypto_path, RTLD_LAZY | RTLD_LOCAL), *sh = ch ? dlopen(ssl_path, RTLD_LAZY | RTLD_LOCAL) : NULL;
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
    g_ssl = api; return true;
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
        for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]) && !loaded; i++) loaded = try_open_ssl_pair(pairs[i].crypto, pairs[i].ssl);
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
                dlclose(g_ssl.ssl_handle); dlclose(g_ssl.crypto_handle); memset(&g_ssl, 0, sizeof(g_ssl));
            }
        }
        if (g_tls_state == 0) g_tls_state = -1;
    }
    bool ready = (g_tls_state == 1); pthread_mutex_unlock(&g_tls_mu); return ready;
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

bool net_normalize_pin_hex(const char *pin, char out[65]) {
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

static bool is_ip_literal(const char *host) { struct in_addr v4; struct in6_addr v6; return host && host[0] && (inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1); }

static int set_fd_nonblocking(int fd) { return peerd_set_nb_cloexec(fd); }
int peerd_set_nb_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0), fd_fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0 || (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)) return -1;
    if (fd_fl >= 0 && !(fd_fl & FD_CLOEXEC)) (void)fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC);
    return 0;
}
int peerd_connect_loopback_nb(uint16_t port, int *out_rc) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0 || peerd_set_nb_cloexec(fd) != 0) { if (fd >= 0) close(fd); return -1; }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = { htonl(INADDR_LOOPBACK) } };
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (out_rc) *out_rc = rc;
    return fd;
}
int peerd_bind_listen(const char *bind_addr, Buf *out_disp) {
    const char *spec = (bind_addr && *bind_addr) ? bind_addr : "0.0.0.0:7473", *col = strrchr(spec, ':');
    char host[128] = "0.0.0.0", port_s[16] = "7473", abuf[64] = "0.0.0.0", pbuf[16] = "7473";
    if (spec[0] == '[') {
        const char *rb = strchr(spec, ']');
        if (!rb || rb[1] != ':' || (size_t)(rb - spec - 1) >= sizeof(host)) return -1;
        memcpy(host, spec + 1, (size_t)(rb - spec - 1)); host[rb - spec - 1] = '\0'; snprintf(port_s, sizeof(port_s), "%s", rb + 2);
    } else if (col) {
        size_t hl = (size_t)(col - spec); if (hl >= sizeof(host)) return -1;
        if (hl > 0) { memcpy(host, spec, hl); host[hl] = '\0'; }
        snprintf(port_s, sizeof(port_s), "%s", col + 1);
    } else snprintf(port_s, sizeof(port_s), "%s", spec);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE }, *res = NULL;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return -1;
    int lfd = -1, one = 1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) &&
            !bind(fd, rp->ai_addr, rp->ai_addrlen) && !listen(fd, 64) && !peerd_set_nb_cloexec(fd)) { lfd = fd; break; }
        if (fd >= 0) close(fd);
    }
    freeaddrinfo(res); if (lfd < 0) return -1;
    struct sockaddr_storage ss; socklen_t sl = sizeof(ss);
    if (!getsockname(lfd, (struct sockaddr *)&ss, &sl) && !getnameinfo((struct sockaddr *)&ss, sl, abuf, sizeof(abuf), pbuf, sizeof(pbuf), NI_NUMERICHOST | NI_NUMERICSERV))
        buf_printf(out_disp, "%s:%s", abuf, pbuf);
    else buf_printf(out_disp, "%s:%s", host, port_s);
    return lfd;
}

int net_remaining_ms(uint64_t dl, bool has_dl) { if (!has_dl) return -1; uint64_t now = now_mono_ms(); return (now >= dl) ? 0 : (dl - now > (uint64_t)INT_MAX) ? INT_MAX : (int)(dl - now); }

int net_poll_fd_dl(int fd, short events, uint64_t dl, bool has_dl, volatile sig_atomic_t *cancel) {
    for (;;) {
        if (cancel && *cancel) return -2;
        int wait_ms = net_remaining_ms(dl, has_dl);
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
    int prc = net_poll_fd_dl(fd, ev, dl, has_dl, cancel);
    return (prc > 0) ? 1 : prc;
}

static bool ssl_handshake(void *ssl, int fd, int timeout_ms, bool is_server, volatile sig_atomic_t *cancel) {
    bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_mono_ms() + (uint64_t)timeout_ms) : 0;
    for (;;) {
        if (cancel && *cancel) return false;
        int rc = is_server ? g_ssl.SSL_accept(ssl) : g_ssl.SSL_connect(ssl);
        if (rc == 1) return true;
        if (ssl_wait_io(ssl, fd, rc, dl, has_dl, cancel) <= 0) return false;
    }
}

int net_io_write_all_c(int fd, void *ssl, const void *buf, size_t len, int timeout_ms, volatile sig_atomic_t *cancel) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0; bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_mono_ms() + (uint64_t)timeout_ms) : 0;
    while (sent < len) {
        if (cancel && *cancel) return -2;
        size_t rem = len - sent;
        ssize_t rc = ssl ? (ssize_t)g_ssl.SSL_write(ssl, p + sent, (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem)
                         : send(fd, p + sent, rem, MSG_NOSIGNAL);
        if (rc > 0) { sent += (size_t)rc; continue; }
        if (!ssl && rc < 0 && errno == EINTR) continue;
        if (!ssl && !(rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) return -1;
        int w = ssl ? ssl_wait_io(ssl, fd, (int)rc, dl, has_dl, cancel) : net_poll_fd_dl(fd, POLLOUT, dl, has_dl, cancel);
        if (w <= 0) return (w == -2) ? -2 : -1;
    }
    return 0;
}

ssize_t net_io_read_some(int fd, void *ssl, void *buf, size_t cap, int timeout_ms, volatile sig_atomic_t *cancel) {
    if (cap == 0) return 0;
    bool has_dl = (timeout_ms > 0);
    uint64_t dl = has_dl ? (now_mono_ms() + (uint64_t)timeout_ms) : 0;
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
            } else if (errno == EWOULDBLOCK) errno = EAGAIN;
            return -1;
        }
        int w = ssl ? ssl_wait_io(ssl, fd, (int)rc, dl, has_dl, cancel)
                    : net_poll_fd_dl(fd, POLLIN, dl, has_dl, cancel);
        if (w <= 0) return (ssize_t)w;
    }
}

/* ---------- Server TLS Helper APIs (for peerd) ---------- */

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
    int rc = x509_sha256_hex(x509, out_fp); g_ssl.X509_free(x509); return rc;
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
    wrap->ctx = ctx; return wrap;
}

void bs_tls_server_ctx_free(BsTlsCtx *ctx) { if (!ctx) return; if (ctx->ctx && g_tls_state == 1) g_ssl.SSL_CTX_free(ctx->ctx); free(ctx); }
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
    return (err == BS_SSL_ERROR_WANT_READ) ? 0 : (err == BS_SSL_ERROR_WANT_WRITE) ? 2 : -1;
}
BsTlsConn *bs_tls_server_accept(BsTlsCtx *ctx, int fd, int timeout_ms) {
    BsTlsConn *conn = bs_tls_server_conn_new(ctx, fd);
    if (!conn) return NULL;
    if (!ssl_handshake(conn->ssl, fd, timeout_ms, true, NULL)) { g_ssl.SSL_free(conn->ssl); free(conn); return NULL; }
    return conn;
}

ssize_t bs_tls_read(BsTlsConn *conn, void *buf, size_t len, int timeout_ms) {
    return (conn && conn->ssl && buf && len > 0 && g_tls_state == 1) ? net_io_read_some(conn->fd, conn->ssl, buf, len, timeout_ms, NULL) : -1;
}
ssize_t bs_tls_write(BsTlsConn *conn, const void *buf, size_t len, int timeout_ms) {
    if (!conn || !conn->ssl || (!buf && len > 0) || g_tls_state != 1) return -1;
    if (len == 0) return 0;
    if (timeout_ms == 0) {
        int rc = g_ssl.SSL_write(conn->ssl, buf, (len > (size_t)INT_MAX) ? INT_MAX : (int)len);
        if (rc > 0) return (ssize_t)rc;
        int err = g_ssl.SSL_get_error(conn->ssl, rc);
        errno = (err == BS_SSL_ERROR_WANT_READ || err == BS_SSL_ERROR_WANT_WRITE) ? EAGAIN : EIO;
        return -1;
    }
    return (net_io_write_all_c(conn->fd, conn->ssl, buf, len, timeout_ms, NULL) == 0) ? (ssize_t)len : -1;
}
int bs_tls_pending(BsTlsConn *conn) { return (conn && conn->ssl && g_tls_state == 1) ? g_ssl.SSL_pending(conn->ssl) : 0; }
void bs_tls_free(BsTlsConn *conn) { if (!conn) return; if (conn->ssl && g_tls_state == 1) { g_ssl.SSL_shutdown(conn->ssl); g_ssl.SSL_free(conn->ssl); } free(conn); }

/* ---------- Keep-Alive Pool & Client Connection ---------- */

typedef struct { bool in_use; int fd; void *ssl; char key[512]; uint64_t last_used_ms; } PoolSlot;
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static PoolSlot g_pool[HTTP_POOL_MAX];

static void close_raw_conn(int fd, void *ssl) { if (ssl && g_tls_state == 1) g_ssl.SSL_free(ssl); if (fd >= 0) close(fd); }

void net_conn_close(NetHttpConn *c) { if (!c) return; close_raw_conn(c->fd, c->ssl); c->fd = -1; c->ssl = NULL; c->keep_alive = false; }

static void pool_sweep_locked(uint64_t now, bool all) {
    for (size_t i = 0; i < HTTP_POOL_MAX; i++) {
        if (g_pool[i].in_use && (all || now - g_pool[i].last_used_ms > NET_HTTP_POOL_IDLE_TTL_MS)) {
            close_raw_conn(g_pool[i].fd, g_pool[i].ssl);
            g_pool[i].in_use = false; g_pool[i].fd = -1; g_pool[i].ssl = NULL;
        }
    }
}

static bool pool_acquire(const char *key, NetHttpConn *out) {
    *out = (NetHttpConn){ .fd = -1 };
    uint64_t now = now_mono_ms();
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
            *out = (NetHttpConn){ .fd = fd, .ssl = ssl, .from_pool = true, .keep_alive = true };
            snprintf(out->key, sizeof(out->key), "%s", key);
            return true;
        }
        close_raw_conn(fd, ssl);
    }
}

void net_pool_release(NetHttpConn *c) {
    if (!c || c->fd < 0) return;
    if (!c->keep_alive || !c->key[0]) { net_conn_close(c); return; }
    uint64_t now = now_mono_ms();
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

void http_pool_clear(void) { pthread_mutex_lock(&g_pool_mu); pool_sweep_locked(0, true); pthread_mutex_unlock(&g_pool_mu); }

void net_set_tcp_keepalive(int fd) {
    int one = 1, ki = 30, kv = 10, kc = 3; (void)ki; (void)kv; (void)kc;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &ki, sizeof(ki));
#elif defined(TCP_KEEPALIVE)
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &ki, sizeof(ki));
#endif
#ifdef TCP_KEEPINTVL
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &kv, sizeof(kv));
#endif
#ifdef TCP_KEEPCNT
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &kc, sizeof(kc));
#endif
}
static int connect_one_addr(int family, int socktype, int proto, const struct sockaddr *sa, socklen_t salen, uint64_t dl, volatile sig_atomic_t *cancel) {
    if (cancel && *cancel) return -1;
    int fd = socket(family, socktype, proto), err = 0; socklen_t slen = sizeof(err);
    if (fd < 0) return -1;
    if (set_fd_nonblocking(fd) == 0) {
        net_set_tcp_keepalive(fd);
#ifdef SO_NOSIGPIPE
        { int one = 1; (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); }
#endif
        if (connect(fd, sa, salen) == 0 || (errno == EINPROGRESS && net_poll_fd_dl(fd, POLLOUT, dl, true, cancel) > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &slen) == 0 && err == 0)) return fd;
    }
    close(fd); return -1;
}
static int tcp_connect_host(const char *host, uint16_t port, int timeout_ms, volatile sig_atomic_t *cancel) {
    if (cancel && *cancel) return -1;
    uint64_t dl = now_mono_ms() + (uint64_t)((timeout_ms > 0) ? timeout_ms : NET_HTTP_DEFAULT_TO_MS);
    struct sockaddr_in sa4 = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (strcasecmp(host, "localhost") == 0) {
        sa4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int fd = connect_one_addr(AF_INET, SOCK_STREAM, 0, (const struct sockaddr *)&sa4, sizeof(sa4), dl, cancel);
        if (fd >= 0) return fd;
    } else if (inet_pton(AF_INET, host, &sa4.sin_addr) == 1) return connect_one_addr(AF_INET, SOCK_STREAM, 0, (const struct sockaddr *)&sa4, sizeof(sa4), dl, cancel);
    else {
        struct sockaddr_in6 sa6 = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
        if (inet_pton(AF_INET6, host, &sa6.sin6_addr) == 1) return connect_one_addr(AF_INET6, SOCK_STREAM, 0, (const struct sockaddr *)&sa6, sizeof(sa6), dl, cancel);
    }
    char pstr[8]; snprintf(pstr, sizeof(pstr), "%u", (unsigned)port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) return -1;
    size_t rem_cand = 0; for (struct addrinfo *rp = res; rp; rp = rp->ai_next) rem_cand++;
    int out_fd = -1;
    for (struct addrinfo *rp = res; rp && out_fd < 0 && !(cancel && *cancel); rp = rp->ai_next, rem_cand--) {
        int rem = net_remaining_ms(dl, true); if (rem <= 0) break;
        uint64_t slice = (rem_cand > 1) ? ((uint64_t)rem / rem_cand) : (uint64_t)rem;
        if (slice < 250 && (uint64_t)rem >= 250) slice = 250; else if (!slice) slice = (uint64_t)rem;
        uint64_t c_dl = now_mono_ms() + slice; if (c_dl > dl) c_dl = dl;
        out_fd = connect_one_addr(rp->ai_family, rp->ai_socktype, rp->ai_protocol, rp->ai_addr, rp->ai_addrlen, c_dl, cancel);
    }
    freeaddrinfo(res); return out_fd;
}
int net_conn_open_c(const char *host, uint16_t port, bool is_https, const char *pin_norm, int timeout_ms, volatile sig_atomic_t *cancel, NetHttpConn *out) {
    if (cancel && *cancel) return -2;
    char key[512]; snprintf(key, sizeof(key), "%s:%s:%u:%s", is_https ? "https" : "http", host, (unsigned)port, pin_norm);
    if (pool_acquire(key, out)) return 0;
    if (is_https && !tls_ensure_loaded()) return -1;
    int fd = tcp_connect_host(host, port, timeout_ms, cancel); if (fd < 0) return (cancel && *cancel) ? -2 : -1;
    void *ssl = NULL;
    if (is_https) {
        bool has_pin = (pin_norm[0] != '\0'), ip_lit = is_ip_literal(host), tls_ok = true;
        ssl = g_ssl.SSL_new(has_pin ? g_client_ctx_pinned : g_client_ctx_verify);
        if (!ssl || g_ssl.SSL_set_fd(ssl, fd) != 1) tls_ok = false;
        if (tls_ok && !ip_lit) g_ssl.SSL_ctrl(ssl, BS_SSL_CTRL_SET_TLSEXT_HOSTNAME, BS_TLSEXT_NAMETYPE_host_name, (void *)host);
        if (tls_ok && !has_pin) {
            void *param = (ip_lit && g_ssl.SSL_get0_param && g_ssl.X509_VERIFY_PARAM_set1_ip_asc) ? g_ssl.SSL_get0_param(ssl) : NULL;
            tls_ok = param ? (g_ssl.X509_VERIFY_PARAM_set1_ip_asc(param, host) == 1) : (!ip_lit && g_ssl.SSL_set1_host(ssl, host) == 1);
        }
        if (tls_ok) tls_ok = ssl_handshake(ssl, fd, (timeout_ms > 0) ? timeout_ms : NET_HTTP_DEFAULT_TO_MS, false, cancel);
        if (tls_ok && has_pin) {
            void *cert = g_ssl.SSL_get_peer_cert(ssl); char got_fp[65]; int fprc = cert ? x509_sha256_hex(cert, got_fp) : -1;
            if (cert) g_ssl.X509_free(cert);
            tls_ok = (fprc == 0 && ct_eq(got_fp, pin_norm));
        }
        if (!tls_ok) { close_raw_conn(fd, ssl); return (cancel && *cancel) ? -2 : -1; }
    }
    *out = (NetHttpConn){ .fd = fd, .ssl = ssl, .keep_alive = true }; snprintf(out->key, sizeof(out->key), "%s", key);
    return 0;
}
