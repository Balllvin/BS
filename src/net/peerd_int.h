#ifndef BS_PEERD_INT_H
#define BS_PEERD_INT_H

#include "bs.h"

#define PEERD_MAX_CONNS      32
#define PEERD_IO_BUF         16384
#define PEERD_MAX_BODY       (16U * 1024U * 1024U)
#define PEERD_MAX_PROXY_BODY (128U * 1024U * 1024U)
#define PEERD_CACHE_CAP      256

typedef enum {
    ST_FREE = 0,
    ST_TLS_ACCEPT,
    ST_READ_REQ,
    ST_WRITE_RESP,
    ST_PROXY_CONN,
    ST_PROXY_STREAM
} PeerdConnState;

typedef struct {
    int fd;
    int up_fd;
    BsTlsConn *tls;
    PeerdConnState st;
    Buf in_buf;
    Buf out_buf;
    Buf up_out;
    uint64_t req_body_rem;
    bool close_after_write;
    bool up_eof;
    uint64_t tls_dl;
} PeerdConn;

int peerd_set_nb_cloexec(int fd);
int peerd_connect_loopback_nb(uint16_t port, int *out_rc);
Json *peerd_read_json_obj(Arena *a, const char *path, size_t max_b);
void peerd_queue_resp(PeerdConn *c, int code, const char *reason, const char *ctype,
                      const void *body, size_t blen, bool close_c);
void peerd_queue_err(PeerdConn *c, int code, const char *reason, const char *msg, bool close_c);

void peerd_refresh_live_servers(bool force);
void peerd_free_live_servers(void);
bool peerd_is_port_allowed(uint16_t port);
void peerd_dispatch_route(PeerdConn *c, const char *method, const char *target,
                          const char *body, uint64_t cl, bool want_close,
                          const char *fp, uint64_t start_ms);
void peerd_free_hcache(void);

#endif
