#ifndef BS_NET_H
#define BS_NET_H

#include "bs_types.h"

/* ---------- TLS + HTTP/1.1 (lazy dlopen libssl + libcrypto) ---------- */

typedef struct {
    int status;
    char *content_type;
    char *location;
    Buf body;
} HttpResponse;

typedef struct {
    const char *name;
    const char *value;
} HttpHeader;

typedef int (*http_chunk_cb)(const char *data, size_t len, void *ctx);
typedef int (*http_sse_cb)(const char *event_name, const char *data, size_t len, void *ctx);

bool tls_available(void);
void http_response_free(HttpResponse *r);
int http_request(const char *method, const char *url,
                 const HttpHeader *headers, size_t n_headers,
                 const void *body, size_t body_len,
                 const char *pin_fp_hex, int timeout_ms,
                 HttpResponse *out);
int http_stream_sse(const char *method, const char *url,
                    const HttpHeader *headers, size_t n_headers,
                    const void *body, size_t body_len,
                    const char *pin_fp_hex, int timeout_ms,
                    volatile sig_atomic_t *cancel_flag,
                    int *out_status, Buf *out_err_body,
                    http_sse_cb cb, void *ctx);
int http_download_file(const char *url, const HttpHeader *headers, size_t n_headers,
                       const char *dest_path, int timeout_ms, uint64_t *out_bytes);
void http_pool_clear(void);

typedef struct BsTlsCtx BsTlsCtx;
typedef struct BsTlsConn BsTlsConn;

bool bs_tls_available(void);
int bs_tls_cert_fingerprint_pem(const char *cert_pem, char out_fp[65]);
BsTlsCtx *bs_tls_server_ctx_new(const char *cert_pem, const char *key_pem);
void bs_tls_server_ctx_free(BsTlsCtx *ctx);
BsTlsConn *bs_tls_server_accept(BsTlsCtx *ctx, int fd, int timeout_ms);
BsTlsConn *bs_tls_server_conn_new(BsTlsCtx *ctx, int fd);
int bs_tls_accept_step(BsTlsConn *conn); /* 1=done, 0=again, -1=err */
ssize_t bs_tls_read(BsTlsConn *conn, void *buf, size_t len, int timeout_ms);
ssize_t bs_tls_write(BsTlsConn *conn, const void *buf, size_t len, int timeout_ms);
int bs_tls_pending(BsTlsConn *conn);
void bs_tls_free(BsTlsConn *conn);

#endif
