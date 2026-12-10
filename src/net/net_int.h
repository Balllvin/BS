#ifndef BS_NET_INT_H
#define BS_NET_INT_H

#include "bs.h"

#define NET_HTTP_POOL_IDLE_TTL_MS 90000ULL
#define NET_HTTP_MAX_BODY_BYTES   (16U * 1024U * 1024U)
#define NET_HTTP_MAX_HEADER_BYTES (64U * 1024U)
#define NET_HTTP_DEFAULT_TO_MS    30000
#define NET_HTTP_MAX_REDIRECTS    5

typedef struct {
    int fd;
    void *ssl;
    bool from_pool;
    bool keep_alive;
    char key[512];
} NetHttpConn;

bool net_normalize_pin_hex(const char *pin, char out[65]);
int net_remaining_ms(uint64_t dl, bool has_dl);
int net_poll_fd_dl(int fd, short events, uint64_t dl, bool has_dl,
                   volatile sig_atomic_t *cancel);
int net_io_write_all(int fd, void *ssl, const void *buf, size_t len, int timeout_ms);
ssize_t net_io_read_some(int fd, void *ssl, void *buf, size_t cap, int timeout_ms,
                         volatile sig_atomic_t *cancel);
int net_conn_open(const char *host, uint16_t port, bool is_https,
                  const char *pin_norm, int timeout_ms, NetHttpConn *out);
void net_conn_close(NetHttpConn *c);
void net_pool_release(NetHttpConn *c);

/* ---------- Shared Peers Internal Helpers ---------- */

typedef struct {
    char token[128];
    char fp[65];
    char url[256];
} PeerCred;

typedef struct {
    uint16_t port;
    char **models;
    size_t n_models;
} PeerSrv;

typedef struct {
    bool reachable;
    char target[260];
    char transport[32];
    char os[32];
    char arch[32];
    char version[64];
    char home[PATH_MAX];
    char err[256];
    uint64_t latency_ms;
    PeerSrv *srvs;
    size_t n_srvs;
} PeerProbe;

void peers_buf_jstr(Buf *b, const char *s);
void peers_buf_jstr_or_null(Buf *b, const char *s);
bool peers_valid_peer_name(const char *s);
bool peers_valid_ssh_host(const char *s);
Json *peers_read_json_obj(Arena *a, const char *path, size_t max_b);
int peers_run_proc_io(char *const argv[], const void *in_d, size_t in_l,
                      int to_ms, Buf *out, Buf *err_b);
size_t peers_ssh_targets(const BsConfig *cfg, const char *name,
                         const PeerConfig *peer, const char *out[2]);
int peers_run_ssh(const char *const *targets, size_t nt, const char *rcmd,
                  const void *in_d, size_t in_l, int to_ms,
                  char matched[128], Buf *out, Buf *err_b);
bool peers_resolve_cred(const char *name, const PeerConfig *peer, PeerCred *out);
int peers_peerd_http(const PeerCred *c, const char *m, const char *path,
                     const void *b, size_t bl, int to, HttpResponse *r);
Json *peers_peerd_json(const PeerCred *c, const char *m, const char *p,
                       const void *b, size_t bl, int to, Arena *a);
bool peers_peerd_ok(const PeerCred *c, const char *m, const char *p,
                    const void *b, size_t bl, int to);
void peers_free_probe(PeerProbe *pr);
void peers_probe_peer(const BsConfig *cfg, const char *name,
                      const PeerConfig *peer, PeerProbe *pr);
int peers_install_daemon(uint16_t port, Buf *msg);
int peers_pair_peerd(const char *peer_name, uint16_t port, Buf *msg);

#endif
