#include "bs_agent.h"

#define MCP_DEF_TIMEOUT_MS 30000
#define MCP_PROBE_TIMEOUT_MS 8000

struct McpClient {
    bool is_http;
    int timeout_ms, in_fd, out_fd;
    pid_t pid;
    uint64_t next_id;
    Buf rx;
    char *url;
    char *session_id;
    HttpHeader *headers;
    size_t n_headers;
    pthread_mutex_t mu;
};

static char **merge_env(const HttpHeader *extra, size_t n_extra) {
    char **base = build_sanitized_env(); if (!extra || !n_extra) return base;
    size_t cnt = 0; while (base && base[cnt]) cnt++;
    char **envp = (char **)realloc(base, (cnt + n_extra + 1) * sizeof(char *)); if (!envp) abort();
    for (size_t i = 0; i < n_extra; i++) {
        if (!extra[i].name || !extra[i].value) continue;
        size_t kl = strlen(extra[i].name); Buf kv; buf_init(&kv); buf_printf(&kv, "%s=%s", extra[i].name, extra[i].value);
        bool rep = false;
        for (size_t j = 0; j < cnt && !rep; j++)
            if (!strncmp(envp[j], extra[i].name, kl) && envp[j][kl] == '=') { free(envp[j]); envp[j] = buf_take(&kv, NULL); rep = true; }
        if (!rep) envp[cnt++] = buf_take(&kv, NULL);
    }
    envp[cnt] = NULL; return envp;
}

static Json *parse_http_rpc_body(Arena *a, const HttpResponse *resp, uint64_t id) {
    if (!resp->body.data || !resp->body.len) return NULL;
    bool is_sse = (resp->content_type && strcasestr(resp->content_type, "text/event-stream")) ||
                  !strncmp(resp->body.data, "event:", 6) || !strncmp(resp->body.data, "data:", 5);
    if (!is_sse) return json_parse(a, resp->body.data, resp->body.len, NULL, 0);
    Json *last = NULL; const char *p = resp->body.data, *end = p + resp->body.len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (len > 0 && p[len - 1] == '\r') len--;
        if (len >= 5 && !strncmp(p, "data:", 5)) {
            const char *d = p + 5; size_t dl = len - 5; while (dl && (*d == ' ' || *d == '\t')) { d++; dl--; }
            if (dl > 0 && d[0] == '{') { Json *j = json_parse(a, d, dl, NULL, 0); if (j) { last = j; if ((uint64_t)json_i64(j, "id", -1) == id) return j; } }
        }
        p = nl ? nl + 1 : end;
    }
    return last;
}

static int extract_rpc_result(const Json *msg, Json **out_res, char *err, size_t err_cap) {
    if (!msg || msg->kind != J_OBJ) { if (err) snprintf(err, err_cap, "invalid MCP JSON-RPC response"); return -1; }
    Json *e = json_get(msg, "error");
    if (e && e->kind == J_OBJ) { if (err) snprintf(err, err_cap, "MCP error %lld: %s", (long long)json_i64(e, "code", -32000), json_str(e, "message", "MCP error")); return -1; }
    Json *r = json_get(msg, "result");
    if (!r) { if (err) snprintf(err, err_cap, "MCP response missing result"); return -1; }
    if (out_res) *out_res = r;
    return 0;
}

static int mcp_rpc_locked(McpClient *c, const char *method, const char *params_json, bool is_notify, int timeout_ms,
                          Arena *a, Json **out_res, char *err, size_t err_cap, bool *out_expired) {
    if (out_expired) *out_expired = false;
    if (!c || !method) return -1;
    int tmo = timeout_ms > 0 ? timeout_ms : c->timeout_ms; uint64_t rid = is_notify ? 0 : c->next_id++;
    Buf req; buf_init(&req); buf_puts(&req, "{\"jsonrpc\":\"2.0\"");
    if (!is_notify) buf_printf(&req, ",\"id\":%llu", (unsigned long long)rid);
    buf_puts(&req, ",\"method\":"); bs_jstr(&req, method);
    if (params_json && params_json[0]) buf_printf(&req, ",\"params\":%s", params_json);
    buf_puts(&req, "}\n");
    if (c->is_http) {
        HttpHeader *hdrs = (HttpHeader *)malloc((c->n_headers + 3) * sizeof(HttpHeader)); if (!hdrs) abort();
        size_t nh = 0; bool has_ct = false, has_acc = false;
        for (size_t i = 0; i < c->n_headers; i++) {
            if (!strcasecmp(c->headers[i].name, "content-type")) has_ct = true;
            if (!strcasecmp(c->headers[i].name, "accept")) has_acc = true;
            if ((c->session_id && c->session_id[0]) && !strcasecmp(c->headers[i].name, "mcp-session-id")) continue;
            hdrs[nh++] = c->headers[i];
        }
        if (!has_ct) hdrs[nh++] = (HttpHeader){"Content-Type", "application/json"};
        if (!has_acc) hdrs[nh++] = (HttpHeader){"Accept", "application/json, text/event-stream"};
        if ((c->session_id && c->session_id[0])) hdrs[nh++] = (HttpHeader){"Mcp-Session-Id", c->session_id};
        HttpResponse resp = {0};
        int rc = http_request("POST", c->url, hdrs, nh, req.data, req.len - 1, NULL, tmo, &resp);
        free(hdrs); buf_free(&req);
        if (rc != 0 || resp.status < 200 || resp.status >= 300) {
            if (rc == 0 && out_expired && c->session_id && c->session_id[0] && (resp.status == 404 ||
                (resp.status == 400 && resp.body.data && resp.body.len && bs_fast_memmem_ci(resp.body.data, resp.body.len, "session", 7))))
                *out_expired = true;
            if (err) { if (rc != 0) snprintf(err, err_cap, "MCP HTTP transport error"); else snprintf(err, err_cap, "MCP HTTP %d", resp.status); }
            http_response_free(&resp); return -1;
        }
        if (resp.mcp_session_id && resp.mcp_session_id[0]) { free(c->session_id); c->session_id = bs_strdup(resp.mcp_session_id); }
        if (is_notify) { http_response_free(&resp); return 0; }
        Json *msg = parse_http_rpc_body(a, &resp, rid); http_response_free(&resp);
        return extract_rpc_result(msg, out_res, err, err_cap);
    }
    uint64_t deadline = now_mono_ms() + (uint64_t)tmo;
    for (size_t off = 0; off < req.len;) {
        uint64_t cur = now_mono_ms();
        if (cur >= deadline) { buf_free(&req); if (err) snprintf(err, err_cap, "MCP stdin write timed out"); return -1; }
        ssize_t nw = write(c->in_fd, req.data + off, req.len - off);
        if (nw > 0) { off += (size_t)nw; continue; }
        if (nw < 0 && errno == EINTR) continue;
        if (nw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t rem = deadline - cur;
            struct pollfd pf = { c->in_fd, POLLOUT, 0 };
            int pr = poll(&pf, 1, rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem);
            if (pr > 0) continue;
            if (pr < 0 && errno == EINTR) continue;
        }
        buf_free(&req); if (err) snprintf(err, err_cap, "MCP stdin write failed"); return -1;
    }
    buf_free(&req);
    if (is_notify) return 0;
    for (;;) {
        char *nl = c->rx.data ? (char *)memchr(c->rx.data, '\n', c->rx.len) : NULL;
        if (!nl) {
            if (c->rx.len >= (16U * 1024U * 1024U)) { if (err) snprintf(err, err_cap, "MCP response exceeded 16 MiB"); return -1; }
            uint64_t cur = now_mono_ms(); if (cur >= deadline) { if (err) snprintf(err, err_cap, "MCP %s timed out", method); return -1; }
            uint64_t rem = deadline - cur;
            struct pollfd pfd = {c->out_fd, POLLIN, 0}; int pr = poll(&pfd, 1, rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem);
            if (pr < 0) { if (errno == EINTR) continue; if (err) snprintf(err, err_cap, "MCP %s poll failed: %s", method, strerror(errno)); return -1; }
            if (pr == 0) continue;
            char tmp[4096]; ssize_t nr = read(c->out_fd, tmp, sizeof(tmp));
            if (nr > 0) buf_push(&c->rx, tmp, (size_t)nr);
            else if (nr == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { if (err) snprintf(err, err_cap, "MCP server closed stdout"); return -1; }
            continue;
        }
        size_t llen = (size_t)(nl - c->rx.data); Json *msg = json_parse(a, c->rx.data, llen, NULL, 0);
        buf_consume(&c->rx, llen + 1);
        if (msg && (uint64_t)json_i64(msg, "id", -1) == rid) return extract_rpc_result(msg, out_res, err, err_cap);
    }
}

static int mcp_http_init_locked(McpClient *c) {
    free(c->session_id); c->session_id = NULL;
    Arena a; arena_init(&a, 4096); Json *res = NULL;
    int rc = mcp_rpc_locked(c, "initialize", "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"" BS_COMMAND "\",\"version\":\"" BS_VERSION "\"}}", false, c->timeout_ms, &a, &res, NULL, 0, NULL);
    arena_free(&a);
    if (rc != 0) return -1;
    Arena na; arena_init(&na, 1024);
    (void)mcp_rpc_locked(c, "notifications/initialized", NULL, true, c->timeout_ms, &na, NULL, NULL, 0, NULL);
    arena_free(&na);
    return 0;
}

static int mcp_rpc(McpClient *c, const char *method, const char *params_json, bool is_notify, int timeout_ms,
                   Arena *a, Json **out_res, char *err, size_t err_cap) {
    if (!c || !method) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = mcp_rpc_locked(c, method, params_json, is_notify, timeout_ms, a, out_res, err, err_cap, NULL);
    pthread_mutex_unlock(&c->mu);
    return rc;
}

McpClient *mcp_connect(const McpServerConfig *cfg, int timeout_ms) {
    if (!cfg || !cfg->enabled) return NULL;
    int tmo = timeout_ms > 0 ? timeout_ms : MCP_DEF_TIMEOUT_MS;
    McpClient *c = (McpClient *)calloc(1, sizeof(McpClient)); if (!c) abort();
    pthread_mutex_init(&c->mu, NULL); c->timeout_ms = tmo; c->next_id = 1; c->pid = -1; c->in_fd = -1; c->out_fd = -1; buf_init(&c->rx);
    if (cfg->url && cfg->url[0]) {
        c->is_http = true; c->url = bs_strdup(cfg->url);
        if (cfg->n_headers && cfg->headers) {
            c->headers = (HttpHeader *)calloc(cfg->n_headers, sizeof(HttpHeader)); if (!c->headers) abort();
            for (size_t i = 0; i < cfg->n_headers; i++) { c->headers[i].name = bs_strdup(cfg->headers[i].name ? cfg->headers[i].name : ""); c->headers[i].value = bs_strdup(cfg->headers[i].value ? cfg->headers[i].value : ""); }
            c->n_headers = cfg->n_headers;
        }
    } else if (cfg->command && cfg->command[0]) {
        char prog[PATH_MAX];
        if (strchr(cfg->command, '/')) snprintf(prog, sizeof(prog), "%s", cfg->command);
        else if (!find_in_path(cfg->command, prog, sizeof(prog))) { mcp_disconnect(c); return NULL; }
        int ip[2], op[2]; if (pipe(ip) != 0) { mcp_disconnect(c); return NULL; }
        if (pipe(op) != 0) { close(ip[0]); close(ip[1]); mcp_disconnect(c); return NULL; }
        (void)fcntl(ip[0], F_SETFD, FD_CLOEXEC); (void)fcntl(ip[1], F_SETFD, FD_CLOEXEC);
        (void)fcntl(op[0], F_SETFD, FD_CLOEXEC); (void)fcntl(op[1], F_SETFD, FD_CLOEXEC);
        char **envp = merge_env(cfg->env, cfg->n_env), **av = (char **)calloc(cfg->n_args + 2, sizeof(char *)); if (!av) abort();
        av[0] = prog; for (size_t i = 0; i < cfg->n_args; i++) av[i + 1] = cfg->args[i];
        pid_t pid = fork();
        if (pid < 0) { close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); free(av); free_env_list(envp); mcp_disconnect(c); return NULL; }
        if (pid == 0) {
            (void)setpgid(0, 0);
            dup2(ip[0], STDIN_FILENO); dup2(op[1], STDOUT_FILENO);
            int dn = open("/dev/null", O_WRONLY); if (dn >= 0) { dup2(dn, STDERR_FILENO); if (dn > STDERR_FILENO) close(dn); }
            close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); execve(prog, av, envp); _exit(127);
        }
        (void)setpgid(pid, pid);
        free(av); free_env_list(envp); close(ip[0]); close(op[1]);
        int ifl = fcntl(ip[1], F_GETFL, 0); if (ifl >= 0) fcntl(ip[1], F_SETFL, ifl | O_NONBLOCK);
        int fl = fcntl(op[0], F_GETFL, 0); if (fl >= 0) fcntl(op[0], F_SETFL, fl | O_NONBLOCK);
        c->pid = pid; c->in_fd = ip[1]; c->out_fd = op[0];
    } else { mcp_disconnect(c); return NULL; }
    pthread_mutex_lock(&c->mu);
    int rc = mcp_http_init_locked(c);
    pthread_mutex_unlock(&c->mu);
    if (rc != 0) { mcp_disconnect(c); return NULL; }
    return c;
}

void mcp_disconnect(McpClient *c) {
    if (!c) return;
    if (c->in_fd >= 0) close(c->in_fd);
    if (c->out_fd >= 0) close(c->out_fd);
    if (c->pid > 0) bs_kill_pid(c->pid, true);
    buf_free(&c->rx); free(c->url); free(c->session_id);
    for (size_t i = 0; i < c->n_headers; i++) { free((char *)c->headers[i].name); free((char *)c->headers[i].value); }
    free(c->headers); pthread_mutex_destroy(&c->mu); free(c);
}

int mcp_list_tools(McpClient *c, const char *server_name, McpTool **out, size_t *out_n) {
    if (!c || !server_name || !out || !out_n) return -1;
    *out = NULL; *out_n = 0; size_t cap = 0; char *cursor = NULL;
    for (int page = 0; page < 64; page++) {
        Buf prm; buf_init(&prm);
        if (cursor && cursor[0]) { buf_puts(&prm, "{\"cursor\":"); bs_jstr(&prm, cursor); buf_push_c(&prm, '}'); } else buf_puts(&prm, "{}");
        free(cursor); cursor = NULL;
        Arena a; arena_init(&a, 16384); Json *res = NULL;
        int rc = mcp_rpc(c, "tools/list", prm.data, false, c->timeout_ms, &a, &res, NULL, 0); buf_free(&prm);
        if (rc != 0) { arena_free(&a); mcp_tools_free(*out, *out_n); *out = NULL; *out_n = 0; return -1; }
        Json *arr = json_get(res, "tools");
        if (arr && arr->kind == J_ARR) for (size_t i = 0; i < arr->u.arr.len; i++) {
            Json *it = arr->u.arr.items[i]; const char *tn = json_str(it, "name", NULL); if (!tn || !tn[0]) continue;
            Json *sc = json_get(it, "inputSchema"); Buf sb, full; buf_init(&sb); buf_init(&full);
            if (sc && sc->kind == J_OBJ) json_write(&sb, sc); else buf_puts(&sb, "{\"type\":\"object\",\"properties\":{}}");
            buf_printf(&full, "mcp__%s__%s", server_name, tn);
            if (*out_n >= cap) { cap = cap ? cap * 2 : 16; *out = (McpTool *)realloc(*out, cap * sizeof(McpTool)); if (!*out) abort(); }
            (*out)[(*out_n)++] = (McpTool){buf_take(&full, NULL), bs_strdup(server_name), bs_strdup(tn), bs_strdup(json_str(it, "description", "")), buf_take(&sb, NULL)};
        }
        const char *nxt = json_str(res, "nextCursor", NULL); if (nxt && nxt[0]) cursor = bs_strdup(nxt);
        arena_free(&a); if (!cursor) break;
    }
    free(cursor);
    return 0;
}

int mcp_call_tool(McpClient *c, const char *tool_name, const char *args_json, Buf *out) {
    if (!c || !tool_name || !out) return -1;
    buf_clear(out);
    Arena a; arena_init(&a, 16384);
    const char *raw_args = (args_json && args_json[0]) ? args_json : "{}";
    char jerr[128] = {0};
    Json *parsed_args = json_parse(&a, raw_args, strlen(raw_args), jerr, sizeof(jerr));
    if (!parsed_args || parsed_args->kind != J_OBJ) {
        buf_printf(out, "invalid JSON arguments for MCP tool: %s", jerr[0] ? jerr : "object expected");
        arena_free(&a); return -1;
    }
    Buf prm; buf_init(&prm);
    buf_puts(&prm, "{\"name\":"); bs_jstr(&prm, tool_name);
    buf_puts(&prm, ",\"arguments\":"); json_write(&prm, parsed_args); buf_push_c(&prm, '}');
    Json *res = NULL; char err[256] = {0}; bool expired = false;
    pthread_mutex_lock(&c->mu);
    int rc = mcp_rpc_locked(c, "tools/call", prm.data, false, c->timeout_ms, &a, &res, err, sizeof(err), &expired);
    if (rc != 0 && c->is_http && expired) {
        if (mcp_http_init_locked(c) == 0) {
            res = NULL; err[0] = '\0';
            rc = mcp_rpc_locked(c, "tools/call", prm.data, false, c->timeout_ms, &a, &res, err, sizeof(err), NULL);
        } else {
            snprintf(err, sizeof(err), "MCP session expired; this tool call was not run");
        }
    }
    pthread_mutex_unlock(&c->mu);
    buf_free(&prm);
    if (rc != 0) { buf_puts(out, err[0] ? err : "MCP tools/call failed"); arena_free(&a); return -1; }
    bool is_err = json_bool(res, "isError", false); Json *content = json_get(res, "content");
    if (content && content->kind == J_ARR && content->u.arr.len > 0) {
        for (size_t i = 0; i < content->u.arr.len; i++) {
            Json *it = content->u.arr.items[i]; if (i) buf_push_c(out, '\n');
            if (!strcmp(json_str(it, "type", ""), "text")) buf_puts(out, json_str(it, "text", "")); else json_write(out, it);
        }
    } else json_write(out, res);
    arena_free(&a); return is_err ? -1 : 0;
}

void mcp_tools_free(McpTool *t, size_t n) {
    if (!t) return;
    for (size_t i = 0; i < n; i++) { free(t[i].name); free(t[i].server); free(t[i].tool_name); free(t[i].description); free(t[i].schema_json); }
    free(t);
}

/* ---------- MCP CLI ---------- */

static int find_mcp_idx(const BsConfig *cfg, const char *name) {
    for (size_t i = 0; i < cfg->n_mcp_servers; i++) if (cfg->mcp_servers[i].name && !strcmp(cfg->mcp_servers[i].name, name)) return (int)i;
    return -1;
}
static bool valid_mcp_name(const char *s) {
    if (!s || !s[0]) return false;
    for (size_t i = 0; s[i]; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '.' && s[i] != '-') return false;
    return true;
}
static int parse_kv_pair(const char *s, char sep, HttpHeader *out) {
    const char *p = strchr(s, sep); if (!p || p == s) return -1;
    size_t kl = (size_t)(p - s); char *k = (char *)malloc(kl + 1); if (!k) abort();
    memcpy(k, s, kl); k[kl] = '\0'; trim_ascii(k); char *v = bs_strdup(p + 1); trim_ascii(v);
    if (!k[0]) { free(k); free(v); return -1; }
    out->name = k; out->value = v; return 0;
}
static void free_hdr_arr(HttpHeader *h, size_t n) { for (size_t i = 0; i < n; i++) { free((char *)h[i].name); free((char *)h[i].value); } }
static void free_mcp_cfg_fields(McpServerConfig *m) {
    free(m->name); free(m->kind); free(m->command); free(m->url); str_list_free(m->args, m->n_args);
    free_hdr_arr(m->env, m->n_env); free(m->env); free_hdr_arr(m->headers, m->n_headers); free(m->headers); memset(m, 0, sizeof(*m));
}
static void print_mcp_line(const McpServerConfig *m) {
    bool is_h = (m->url && m->url[0]);
    printf("%-18s %-6s %-8s  ", m->name ? m->name : "", is_h ? "http" : "stdio", m->enabled ? "enabled" : "disabled");
    if (is_h) printf("%s\n", m->url);
    else { printf("%s", m->command ? m->command : ""); for (size_t i = 0; i < m->n_args; i++) printf(" %s", m->args[i]); putchar('\n'); }
}

int mcp_cli(int argc, char **argv) {
    int start = (argc > 0 && !strcmp(argv[0], "mcp")) ? 1 : 0;
    const char *sub = (argc > start) ? argv[start] : "list";
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, ".", true); int rc = 0;
    if (!strcmp(sub, "list") || !strcmp(sub, "ls")) {
        if (!cfg.n_mcp_servers) printf("no MCP servers · add one: %s mcp add <name> <command|url> [args...]\n", BS_COMMAND);
        for (size_t i = 0; i < cfg.n_mcp_servers; i++) print_mcp_line(&cfg.mcp_servers[i]);
    } else if (!strcmp(sub, "add")) {
        const char *tr = NULL, *scope = "user", *pos[64]; HttpHeader envs[32], hdrs[32]; size_t n_pos = 0, n_env = 0, n_hdr = 0;
        for (int i = start + 1; i < argc; i++) {
            const char *a = argv[i];
            if ((!strcmp(a, "-t") || !strcmp(a, "--transport")) && i + 1 < argc) tr = argv[++i];
            else if ((!strcmp(a, "-s") || !strcmp(a, "--scope")) && i + 1 < argc) scope = argv[++i];
            else if ((!strcmp(a, "-e") || !strcmp(a, "--env")) && i + 1 < argc) { if (n_env >= 32 || parse_kv_pair(argv[++i], '=', &envs[n_env++]) != 0) { rc = 1; break; } }
            else if ((!strcmp(a, "-H") || !strcmp(a, "--header")) && i + 1 < argc) { if (n_hdr >= 32 || parse_kv_pair(argv[++i], ':', &hdrs[n_hdr++]) != 0) { rc = 1; break; } }
            else if (n_pos < 64) pos[n_pos++] = a;
        }
        if (rc == 0 && strcmp(scope, "project") == 0) {
            fprintf(stderr, "%s mcp add: -s project is not supported yet; use -s user\n", BS_COMMAND);
            free_hdr_arr(envs, n_env); free_hdr_arr(hdrs, n_hdr); config_free(&cfg); return 2;
        }
        if (rc == 0 && tr && strcmp(tr, "stdio") != 0 && strcmp(tr, "http") != 0) {
            fprintf(stderr, "%s mcp add: invalid transport %s (expected stdio or http)\n", BS_COMMAND, tr);
            free_hdr_arr(envs, n_env); free_hdr_arr(hdrs, n_hdr); config_free(&cfg); return 2;
        }
        if (rc != 0 || n_pos < 2 || !valid_mcp_name(pos[0]) || strcmp(scope, "user") != 0) {
            fprintf(stderr, "usage: %s mcp add [-t stdio|http] [-s user] [-e K=V] [-H K:V] <name> <cmd|url> [args...]\n", BS_COMMAND);
            free_hdr_arr(envs, n_env); free_hdr_arr(hdrs, n_hdr); config_free(&cfg); return 1;
        }
        const char *kind = tr ? tr : ((!strncmp(pos[1], "http://", 7) || !strncmp(pos[1], "https://", 8)) ? "http" : "stdio");
        McpServerConfig m; memset(&m, 0, sizeof(m)); m.name = bs_strdup(pos[0]); m.kind = bs_strdup(kind); m.enabled = true;
        if (!strcmp(kind, "http")) {
            m.url = bs_strdup(pos[1]); if (n_hdr) { m.headers = (HttpHeader *)malloc(n_hdr * sizeof(HttpHeader)); memcpy(m.headers, hdrs, n_hdr * sizeof(HttpHeader)); m.n_headers = n_hdr; }
            free_hdr_arr(envs, n_env);
        } else {
            m.command = bs_strdup(pos[1]);
            if (n_pos > 2) { m.n_args = n_pos - 2; m.args = (char **)malloc(m.n_args * sizeof(char *)); for (size_t i = 0; i < m.n_args; i++) m.args[i] = bs_strdup(pos[i + 2]); }
            if (n_env) { m.env = (HttpHeader *)malloc(n_env * sizeof(HttpHeader)); memcpy(m.env, envs, n_env * sizeof(HttpHeader)); m.n_env = n_env; }
            free_hdr_arr(hdrs, n_hdr);
        }
        int idx = find_mcp_idx(&cfg, m.name);
        if (idx >= 0) { free_mcp_cfg_fields(&cfg.mcp_servers[idx]); cfg.mcp_servers[idx] = m; }
        else { cfg.mcp_servers = (McpServerConfig *)realloc(cfg.mcp_servers, (cfg.n_mcp_servers + 1) * sizeof(McpServerConfig)); cfg.mcp_servers[cfg.n_mcp_servers++] = m; }
        rc = (!strcmp(scope, "project") ? config_save_project(&cfg, ".") : config_save_user(&cfg)) == 0 ? 0 : 1;
        if (rc == 0) { printf("added MCP server "); print_mcp_line(&cfg.mcp_servers[find_mcp_idx(&cfg, pos[0])]); }
    } else if (!strcmp(sub, "remove") || !strcmp(sub, "rm")) {
        const char *name = (argc > start + 1) ? argv[start + 1] : ""; int idx = find_mcp_idx(&cfg, name);
        if (idx < 0) { fprintf(stderr, "no MCP server %s\n", name); rc = 1; }
        else {
            free_mcp_cfg_fields(&cfg.mcp_servers[idx]);
            if ((size_t)idx + 1 < cfg.n_mcp_servers) memmove(&cfg.mcp_servers[idx], &cfg.mcp_servers[idx + 1], (cfg.n_mcp_servers - (size_t)idx - 1) * sizeof(McpServerConfig));
            cfg.n_mcp_servers--; rc = config_save_user(&cfg) == 0 ? 0 : 1;
            if (rc == 0) printf("removed MCP server %s\n", name);
        }
    } else if (!strcmp(sub, "enable") || !strcmp(sub, "disable")) {
        const char *name = (argc > start + 1) ? argv[start + 1] : ""; int idx = find_mcp_idx(&cfg, name);
        if (idx < 0) { fprintf(stderr, "no MCP server %s\n", name); rc = 1; }
        else { cfg.mcp_servers[idx].enabled = !strcmp(sub, "enable"); rc = config_save_user(&cfg) == 0 ? 0 : 1; if (rc == 0) printf("%sd MCP server %s\n", sub, name); }
    } else if (!strcmp(sub, "doctor")) {
        const char *filter = (argc > start + 1) ? argv[start + 1] : NULL;
        if (!cfg.n_mcp_servers) printf("no MCP servers configured\n");
        for (size_t i = 0; i < cfg.n_mcp_servers; i++) {
            const McpServerConfig *m = &cfg.mcp_servers[i]; if (filter && (!m->name || strcmp(m->name, filter))) continue;
            if (!m->enabled) { printf("ok   %-18s disabled\n", m->name); continue; }
            McpClient *cl = mcp_connect(m, MCP_PROBE_TIMEOUT_MS);
            if (cl) { printf("ok   %-18s %s initialize ok\n", m->name, cl->is_http ? "http" : "stdio"); mcp_disconnect(cl); }
            else { printf("NO   %-18s failed to connect\n", m->name); rc = 1; }
        }
    } else { fprintf(stderr, "unknown mcp subcommand %s\n", sub); rc = 1; }
    config_free(&cfg); return rc;
}
