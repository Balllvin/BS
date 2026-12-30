#include "bs_agent.h"

typedef struct SubPool SubPool;
static const char k_sub_stopped[] = "The user stopped this subagent. Do not automatically restart it unless asked.";
static const char k_sub_dov_rules[] = "DOV+PS: Single-writer ownership (edit only assigned files; never duplicate or race sibling edits). Emit crisp DIAGNOSIS (exact file:line, defect, verification output) instead of verbose REPORT chatter. Stop once verified.";
const char *bs_agent_subagent_dov_rules(void) { return k_sub_dov_rules; }

typedef struct {
    SubPool *pool;
    char tc_id[96], task_summary[200], last_err[512], *prompt;
    bool valid, started, done, delivered, any_declined, has_thread, joined, user_stopped;
    volatile sig_atomic_t cancel_flag;
    size_t sub_index; int rc, err_http_status; LlmErrorCode err_code; Buf out;
    uint64_t started_ms, finished_ms, total_in, total_out;
    LiveStats last_stats; pthread_t th;
    AgentSession *child;
} BgSub;

struct SubPool {
    AgentSession *parent; BgSub **items;
    size_t n_items, cap_items, active_workers, worker_cap, active_subs, undelivered_done;
    uint64_t next_sub_num; volatile sig_atomic_t shutting_down;
    pthread_mutex_t mu, approve_mu; pthread_cond_t cv;
};

static pthread_mutex_t g_sub_seq_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_sub_seq = 0;

static void compact_oneline(const char *src, char *dst, size_t cap) {
    if (!dst || !cap) return;
    dst[0] = '\0'; if (!src || !*src) return;
    size_t i = 0, w = 0, max_w = cap > 4 ? cap - 4 : cap - 1; bool prev_ws = true;
    while (src[i] && w < max_w) {
        unsigned char c = (unsigned char)src[i++];
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') { if (!prev_ws) { dst[w++] = ' '; prev_ws = true; } }
        else { dst[w++] = (char)c; prev_ws = false; }
    }
    if (src[i] && ((unsigned char)src[i] & 0xC0U) == 0x80U) {
        while (w > 0 && ((unsigned char)dst[w - 1] & 0xC0U) == 0x80U) w--;
        if (w > 0 && ((unsigned char)dst[w - 1] & 0xC0U) == 0xC0U) w--;
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    while (src[i] == '\n' || src[i] == '\r' || src[i] == '\t' || src[i] == ' ') i++;
    dst[w] = '\0';
    if (src[i] && w + 4 <= cap) memcpy(dst + w, "...", 4);
}
static bool slot_dir_path(char *out, size_t cap) { BsPaths bp; bs_paths_get(&bp); return bp.bs_home[0] && bs_path_join2(out, cap, bp.bs_home, "runtime/slots"); }
static int slot_trylock(int fd) { int fr; do { fr = flock(fd, LOCK_EX | LOCK_NB); } while (fr != 0 && errno == EINTR); return fr; }
int bs_agent_slot_acquire(size_t limit, volatile sig_atomic_t *cancel_flag) {
    if (limit == 0) return -2;
    if (limit > 64) limit = 64;
    char dir[PATH_MAX], sp[PATH_MAX + 32];
    if (!slot_dir_path(dir, sizeof(dir)) || ensure_dir_p(dir, 0700) != 0) return -2;
    for (;;) {
        if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE)) return -1;
        bool any_open = false; int open_err = 0;
        for (size_t i = 0; i < limit; i++) {
            snprintf(sp, sizeof(sp), "%s/slot-%02zu", dir, i);
            int fd = open(sp, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
            if (fd < 0) { open_err = errno; continue; }
            any_open = true;
            if (slot_trylock(fd) == 0) return fd;
            close(fd);
        }
        if (!any_open && open_err != EMFILE && open_err != ENFILE) return -2;
        if (!bs_agent_sleep_interruptible(50, cancel_flag)) return -1;
    }
}
void bs_agent_slot_release(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }
size_t bs_agent_slot_active_count(size_t limit) {
    if (limit == 0) return 0;
    if (limit > 64) limit = 64;
    char dir[PATH_MAX], sp[PATH_MAX + 32]; struct stat st;
    if (!slot_dir_path(dir, sizeof(dir)) || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    size_t active = 0;
    for (size_t i = 0; i < limit; i++) {
        snprintf(sp, sizeof(sp), "%s/slot-%02zu", dir, i);
        int fd = open(sp, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (slot_trylock(fd) == 0) flock(fd, LOCK_UN);
        else if (errno == EWOULDBLOCK || errno == EAGAIN) active++;
        close(fd);
    }
    return active;
}
static size_t subagent_worker_cap(const AgentSession *s) {
    size_t cap = s->cfg.max_agents >= 2 ? s->cfg.max_agents : 5;
    if (s->cfg.max_subagents > 0 && s->cfg.max_subagents < cap) cap = s->cfg.max_subagents;
    if (s->cfg.max_total_agents > 0 && bs_route_uses_local_slot(&s->cfg, s->provider, s->active_base_url) && s->cfg.max_total_agents < cap) cap = s->cfg.max_total_agents;
    return cap < 1 ? 1 : cap;
}
static SubPool *load_subpool(const AgentSession *s) { return s ? (SubPool *)__atomic_load_n(&s->sub_pool, __ATOMIC_ACQUIRE) : NULL; }
static SubPool *ensure_subpool(AgentSession *s) {
    if (!s) return NULL;
    SubPool *cur = load_subpool(s); if (cur) return cur;
    SubPool *p = (SubPool *)calloc(1, sizeof(*p)); if (!p) abort();
    p->parent = s; p->worker_cap = subagent_worker_cap(s);
    pthread_mutex_init(&p->mu, NULL); pthread_cond_init(&p->cv, NULL); pthread_mutex_init(&p->approve_mu, NULL);
    __atomic_store_n(&s->sub_pool, p, __ATOMIC_RELEASE);
    return p;
}
static void assign_unique_pool_id(const SubPool *p, const char *raw_id, size_t sub_idx, char *out, size_t cap) {
    char base[80];
    if (raw_id && *raw_id) snprintf(base, sizeof(base), "%s", raw_id); else snprintf(base, sizeof(base), "sub_%zu", sub_idx);
    snprintf(out, cap, "%s", base);
    for (size_t suf = sub_idx; ; suf++) {
        bool dup = false;
        for (size_t k = 0; k < p->n_items; k++) if (!strcmp(p->items[k]->tc_id, out)) { dup = true; break; }
        if (!dup) break;
        snprintf(out, cap, "%s_%zu", base, suf);
    }
}
static ApprovalDecision subagent_approve_cb(const ApprovalRequest *req, void *ctx) {
    BgSub *it = (BgSub *)ctx; SubPool *p = it ? it->pool : NULL;
    if (!p || !p->parent || !p->parent->tctx.approve_cb ||
        __atomic_load_n(&it->cancel_flag, __ATOMIC_ACQUIRE) || __atomic_load_n(&p->shutting_down, __ATOMIC_ACQUIRE)) return APPROVE_DENY;
    pthread_mutex_lock(&p->approve_mu);
    ApprovalDecision d = (__atomic_load_n(&it->cancel_flag, __ATOMIC_ACQUIRE) || __atomic_load_n(&p->shutting_down, __ATOMIC_ACQUIRE))
        ? APPROVE_DENY : p->parent->tctx.approve_cb(req, p->parent->tctx.approve_ctx);
    pthread_mutex_unlock(&p->approve_mu); return d;
}
static void subagent_relay_cb(const AgentUiEvent *ev, void *vctx) {
    BgSub *it = (BgSub *)vctx;
    if (!ev || !ev->kind || !it) return;
    if (!strcmp(ev->kind, "error") && ev->text && ev->text[0]) snprintf(it->last_err, sizeof(it->last_err), "%s", ev->text);
    SubPool *p = it->pool;
    if (!p || __atomic_load_n(&p->shutting_down, __ATOMIC_ACQUIRE) || !p->parent || !p->parent->ev_cb) return;
    if (!strcmp(ev->kind, "stats") && ev->stats && ev->stats->has_stats) {
        it->last_stats = *ev->stats; bs_agent_emit_ev(p->parent, "subagent_stats", NULL, it->tc_id, ev->stats, true); return;
    }
    const char *rkind = NULL, *rtext = ev->text ? ev->text : "";
    bool rok = ev->ok, use_jb = false; Buf jb; buf_init(&jb);
    if (!strcmp(ev->kind, "thinking")) { rkind = "subagent_thinking"; rok = true; }
    else if (!strcmp(ev->kind, "delta")) { rkind = "subagent_delta"; rok = true; }
    else if (!strcmp(ev->kind, "tool_start")) {
        rkind = "subagent_tool_start"; rok = true; use_jb = true;
        buf_push_c(&jb, '{'); bs_jkv_str(&jb, false, "name", ev->tool ? ev->tool : ""); bs_jkv_str(&jb, true, "args", rtext); buf_push_c(&jb, '}');
    } else if (!strcmp(ev->kind, "tool_end")) {
        rkind = "subagent_tool_end"; use_jb = true;
        buf_push_c(&jb, '{'); bs_jkv_str(&jb, false, "name", ev->tool ? ev->tool : "");
        buf_puts(&jb, ",\"output\":"); bs_jstr_n(&jb, rtext, bs_utf8_trunc_len(rtext, 2048)); buf_push_c(&jb, '}');
    } else if (!strcmp(ev->kind, "status") || !strcmp(ev->kind, "error")) {
        rkind = "subagent_status"; rok = !strcmp(ev->kind, "status") ? ev->ok : false;
    }
    if (rkind) bs_agent_emit_ev(p->parent, rkind, use_jb ? jb.data : rtext, it->tc_id, NULL, rok);
    buf_free(&jb);
}

static void subpool_pump_locked(SubPool *p);

static void *bg_sub_thread(void *vctx) {
    BgSub *it = (BgSub *)vctx; SubPool *p = it->pool; AgentSession *s = p->parent;
    it->started_ms = now_ms();
    if (!it->child) {
        buf_puts(&it->out, "subagent error: failed to start child session"); it->rc = -1; it->err_code = LLM_PROVIDER_ERROR;
    } else {
        LlmErrorCode ec = LLM_OK;
        it->rc = agent_run_turn(it->child, it->prompt, NULL, 0, &it->out, &ec);
        it->err_code = ec;
        if (it->child->last_stats.has_stats) it->last_stats = it->child->last_stats;
        it->any_declined = it->child->any_declined; it->total_in = it->child->total_in; it->total_out = it->child->total_out;
        agent_shutdown(it->child); free(it->child); it->child = NULL; free(it->prompt); it->prompt = NULL;
        if (it->rc != 0 && !it->user_stopped) {
            if (__atomic_load_n(&it->cancel_flag, __ATOMIC_ACQUIRE) || ec == LLM_INTERRUPTED) {
                it->user_stopped = true; buf_clear(&it->out); buf_puts(&it->out, k_sub_stopped);
            } else {
                const char *hp = strstr(it->last_err, "HTTP "); if (hp) it->err_http_status = atoi(hp + 5);
                char esum[244] = ""; compact_oneline(it->last_err, esum, sizeof(esum));
                if (esum[0] == '<') snprintf(esum, sizeof(esum), "upstream HTML error response");
                const char *cs = llm_error_code_str(ec), *det = (esum[0] && strcmp(esum, cs)) ? esum : "";
                char hdr[96];
                if (it->err_http_status > 0) snprintf(hdr, sizeof(hdr), "%s, HTTP %d", cs, it->err_http_status);
                else snprintf(hdr, sizeof(hdr), "%s", cs);
                if (it->out.len > 0) buf_printf(&it->out, det[0] ? "\n\n[subagent error (%s): %s]" : "\n\n[subagent error (%s)]", hdr, det);
                else buf_printf(&it->out, det[0] ? "subagent error (%s): %s" : "subagent error (%s)", hdr, det);
            }
        } else if (it->rc == 0 && it->out.len == 0) buf_puts(&it->out, "[subagent completed with no text output]");
    }
    it->finished_ms = now_ms();
    Buf ev_copy; buf_init(&ev_copy);
    buf_puts(&ev_copy, it->out.len ? it->out.data : (it->rc == 0 ? "" : "subagent failed"));
    LiveStats end_st = it->last_stats; bool end_ok = (it->rc == 0);
    pthread_mutex_lock(&p->mu);
    if (!it->done) {
        it->done = true; __atomic_fetch_sub(&p->active_subs, 1, __ATOMIC_ACQ_REL);
        if (!it->delivered) __atomic_fetch_add(&p->undelivered_done, 1, __ATOMIC_ACQ_REL);
    }
    if (p->active_workers > 0) p->active_workers--;
    subpool_pump_locked(p); pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    if (!__atomic_load_n(&p->shutting_down, __ATOMIC_ACQUIRE))
        bs_agent_emit_ev(s, "subagent_end", ev_copy.data, it->tc_id, end_st.has_stats ? &end_st : NULL, end_ok);
    buf_free(&ev_copy); return NULL;
}

static void subpool_pump_locked(SubPool *p) {
    if (!p || __atomic_load_n(&p->shutting_down, __ATOMIC_ACQUIRE)) return;
    size_t cap = p->worker_cap ? p->worker_cap : 5;
    for (size_t i = 0; i < p->n_items && p->active_workers < cap; i++) {
        BgSub *it = p->items[i]; if (!it->valid || it->started || it->done) continue;
        it->started = true;
        pthread_attr_t attr; bool has_attr = (pthread_attr_init(&attr) == 0);
        if (has_attr) pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
        int prc = pthread_create(&it->th, has_attr ? &attr : NULL, bg_sub_thread, it);
        if (has_attr) pthread_attr_destroy(&attr);
        if (prc == 0) { it->has_thread = true; p->active_workers++; }
        else {
            it->rc = -1; it->done = true; it->err_code = LLM_PROVIDER_ERROR;
            buf_puts(&it->out, "subagent error: failed to spawn worker thread");
            __atomic_fetch_sub(&p->active_subs, 1, __ATOMIC_ACQ_REL);
            if (!it->delivered) __atomic_fetch_add(&p->undelivered_done, 1, __ATOMIC_ACQ_REL);
        }
    }
}

static void subpool_join(SubPool *p, bool all) {
    if (!p) return;
    for (;;) {
        BgSub *target = NULL; pthread_t th;
        pthread_mutex_lock(&p->mu);
        for (size_t i = 0; i < p->n_items; i++) {
            BgSub *it = p->items[i];
            if (it->has_thread && !it->joined && (all || (it->done && it->delivered))) { it->joined = true; th = it->th; target = it; break; }
        }
        pthread_mutex_unlock(&p->mu);
        if (!target) break;
        pthread_join(th, NULL);
        if (!all) buf_free(&target->out);
    }
}
static void cond_wait_50ms(pthread_cond_t *cv, pthread_mutex_t *mu) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 25000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(cv, mu, &ts);
}
static bool parent_bg_req(const AgentSession *s) { return s && s->tctx.bg_flag && __atomic_load_n(s->tctx.bg_flag, __ATOMIC_ACQUIRE); }

void bs_agent_cancel_all_subs(AgentSession *s) {
    SubPool *p = load_subpool(s); if (!p) return;
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->n_items; i++) {
        BgSub *it = p->items[i];
        __atomic_store_n(&it->cancel_flag, 1, __ATOMIC_RELEASE);
        if (!it->delivered) { it->delivered = true; if (it->done) __atomic_fetch_sub(&p->undelivered_done, 1, __ATOMIC_ACQ_REL); }
        if (!it->started && !it->done) {
            it->done = true; it->rc = -1; it->user_stopped = true; it->err_code = LLM_INTERRUPTED;
            __atomic_fetch_sub(&p->active_subs, 1, __ATOMIC_ACQ_REL);
            buf_clear(&it->out); buf_puts(&it->out, "subagent error: INTERRUPTED");
        }
    }
    pthread_cond_broadcast(&p->cv); pthread_mutex_unlock(&p->mu);
}

void bs_agent_subpool_free(AgentSession *s) {
    SubPool *p = load_subpool(s); if (!p) return;
    __atomic_store_n(&p->shutting_down, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&p->active_subs, __ATOMIC_ACQUIRE) > 0 && s->tctx.cancel_flag) __atomic_store_n(s->tctx.cancel_flag, 1, __ATOMIC_RELEASE);
    bs_agent_cancel_all_subs(s); subpool_join(p, true);
    __atomic_store_n(&s->sub_pool, NULL, __ATOMIC_RELEASE);
    for (size_t i = 0; i < p->n_items; i++) {
        BgSub *it = p->items[i];
        if (it->child) { agent_shutdown(it->child); free(it->child); it->child = NULL; }
        buf_free(&it->out); free(it->prompt); free(it);
    }
    free(p->items); pthread_mutex_destroy(&p->approve_mu); pthread_cond_destroy(&p->cv); pthread_mutex_destroy(&p->mu); free(p);
}

size_t bs_agent_active_sub_count(const AgentSession *s) { SubPool *p = load_subpool(s); return p ? __atomic_load_n(&p->active_subs, __ATOMIC_ACQUIRE) : 0; }
bool bs_agent_has_undelivered_subs(const AgentSession *s) { SubPool *p = load_subpool(s); return p ? __atomic_load_n(&p->undelivered_done, __ATOMIC_ACQUIRE) > 0 : false; }
bool bs_agent_sub_is_active(const AgentSession *s, const char *id) {
    SubPool *p = load_subpool(s); if (!p || !id || !*id) return false;
    bool act = false; pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->n_items; i++) if (!strcmp(p->items[i]->tc_id, id)) { act = !p->items[i]->done; break; }
    pthread_mutex_unlock(&p->mu); return act;
}
bool bs_agent_sub_wake_check(void *ctx, const char *id, bool *out_known) {
    const AgentSession *s = (const AgentSession *)ctx; SubPool *p = load_subpool(s);
    if (out_known) *out_known = false;
    if (!p) return false;
    bool any_ready = __atomic_load_n(&p->undelivered_done, __ATOMIC_ACQUIRE) > 0;
    if (!id || !*id) return any_ready;
    size_t num = (id[0] == '#' && isdigit((unsigned char)id[1])) ? (size_t)strtoull(id + 1, NULL, 10) : 0;
    bool ready = any_ready; pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->n_items; i++) {
        if (!strcmp(p->items[i]->tc_id, id) || (num > 0 && p->items[i]->sub_index == num)) { if (out_known) *out_known = true; if (p->items[i]->done) ready = true; break; }
    }
    pthread_mutex_unlock(&p->mu); return ready;
}

static int subpool_wait_locked(AgentSession *s, SubPool *p, BgSub **batch, size_t n_batch, bool *hard_cancelled) {
    for (;;) {
        if (__atomic_load_n(&p->undelivered_done, __ATOMIC_ACQUIRE) > 0) return 1;
        if (batch) {
            bool any_act = false; for (size_t i = 0; i < n_batch; i++) if (!batch[i]->done) { any_act = true; break; }
            if (!any_act) return 0;
        } else if (__atomic_load_n(&p->active_subs, __ATOMIC_ACQUIRE) == 0) return 0;
        if (parent_bg_req(s)) { if (!bs_agent_is_cancelled(s) && s->tctx.bg_flag) __atomic_store_n(s->tctx.bg_flag, 0, __ATOMIC_RELEASE); return 0; }
        if (bs_agent_is_cancelled(s)) {
            if (hard_cancelled) *hard_cancelled = true;
            pthread_mutex_unlock(&p->mu); bs_agent_cancel_all_subs(s); pthread_mutex_lock(&p->mu); return -1;
        }
        cond_wait_50ms(&p->cv, &p->mu);
    }
}

int bs_agent_wait_any_sub(AgentSession *s) {
    SubPool *p = load_subpool(s); if (!p) return 0;
    pthread_mutex_lock(&p->mu); int res = subpool_wait_locked(s, p, NULL, 0, NULL); pthread_mutex_unlock(&p->mu); return res;
}

size_t bs_agent_drain_completed_subs(AgentSession *s, size_t turn_num) {
    SubPool *p = load_subpool(s); if (!p) return 0;
    size_t delivered = 0;
    for (;;) {
        BgSub *it = NULL; pthread_mutex_lock(&p->mu);
        for (size_t i = 0; i < p->n_items; i++) {
            if (p->items[i]->done && !p->items[i]->delivered) { it = p->items[i]; it->delivered = true; __atomic_fetch_sub(&p->undelivered_done, 1, __ATOMIC_ACQ_REL); break; }
        }
        pthread_mutex_unlock(&p->mu);
        if (!it) break;
        if (it->any_declined) s->any_declined = true;
        s->total_in += it->total_in; s->total_out += it->total_out;
        uint64_t dms = (it->finished_ms >= it->started_ms && it->started_ms > 0) ? (it->finished_ms - it->started_ms) : 0;
        char perf[64] = ""; if (it->last_stats.has_stats && it->last_stats.decode_tok_s > 0.0) snprintf(perf, sizeof(perf), ", %.0f tok/s", it->last_stats.decode_tok_s);
        Buf msg, ev; buf_init(&msg); buf_init(&ev);
        if (it->user_stopped) buf_printf(&msg, "[Subagent #%zu (%s) stopped by user: %s]", it->sub_index, it->tc_id, k_sub_stopped);
        else buf_printf(&msg, "[Subagent #%zu (%s) %s in %.1fs%s]:\n%s", it->sub_index, it->tc_id, it->rc == 0 ? "completed" : "failed", (double)dms / 1000.0, perf, it->out.data ? it->out.data : "");
        bs_agent_push_user_msg(s, msg.data, msg.len);
        buf_printf(&ev, "{\"turn\":%zu,\"source\":{\"kind\":\"subagent\",\"id\":", turn_num);
        bs_jstr(&ev, it->tc_id); buf_puts(&ev, "},\"content\":"); bs_jstr_n(&ev, msg.data, msg.len); buf_push_c(&ev, '}');
        bs_agent_append_session_str(s, "user/message", ev.data);
        char st[128]; snprintf(st, sizeof(st), "Subagent #%zu %s (%.1fs%s) \xe2\x80\x94 delivered to agent", it->sub_index, it->user_stopped ? "stopped by user" : (it->rc == 0 ? "done" : "error"), (double)dms / 1000.0, perf);
        bs_agent_emit_ev(s, "status", st, NULL, NULL, it->rc == 0);
        buf_free(&msg); buf_free(&ev); delivered++;
    }
    subpool_join(p, false); return delivered;
}

static void init_sub_child(AgentSession *s, BgSub *it, const char *rm, const char *re) {
    AgentSession *ch = (AgentSession *)calloc(1, sizeof(*ch)); if (!ch) abort();
    if (bs_agent_start_inner(ch, &s->cfg, s->tctx.cwd, NULL, false, s->no_session, s->tctx.subagent_depth + 1, s->session_id,
                             &s->tctx.hidden, s->tctx.mcp_clients, s->tctx.n_mcp_clients, s->tctx.mcp_tools, s->tctx.n_mcp_tools) != 0) { free(ch); return; }
    snprintf(ch->provider, sizeof(ch->provider), "%s", s->provider); snprintf(ch->model, sizeof(ch->model), "%.159s", s->effective_model[0] ? s->effective_model : s->model); snprintf(ch->effort, sizeof(ch->effort), "%s", s->effort); snprintf(ch->lora_override, sizeof(ch->lora_override), "%s", s->lora_override);
    ch->tctx.mode = s->tctx.mode; ch->tctx.sandbox = s->tctx.sandbox; ch->tctx.allow_net = s->tctx.allow_net;
    if (s->tctx.approve_cb) { ch->tctx.approve_cb = subagent_approve_cb; ch->tctx.approve_ctx = it; }
    ch->tctx.cancel_flag = &it->cancel_flag; ch->disable_web_search = s->disable_web_search;
    if (s->allowed_tools_csv) ch->allowed_tools_csv = bs_strdup(s->allowed_tools_csv);
    if (s->disallowed_tools_csv) ch->disallowed_tools_csv = bs_strdup(s->disallowed_tools_csv);
    if (s->extra_rules && s->extra_rules[0]) {
        if (strstr(s->extra_rules, "DOV+PS:")) ch->extra_rules = bs_strdup(s->extra_rules);
        else { Buf rb; buf_init(&rb); buf_printf(&rb, "%s\n%s", s->extra_rules, k_sub_dov_rules); ch->extra_rules = buf_take(&rb, NULL); }
    } else ch->extra_rules = bs_strdup(k_sub_dov_rules);
    ch->ev_cb = subagent_relay_cb; ch->ev_ctx = it;
    bool ovr_m = (rm && *rm) || (s->cfg.subagent_model && *s->cfg.subagent_model && s->cfg.subagent_model_mode && !strcmp(s->cfg.subagent_model_mode, "fixed"));
    if (rm && *rm) split_model_target(rm, s->provider, ch->provider, sizeof(ch->provider), ch->model, sizeof(ch->model));
    else if (ovr_m) split_model_target(s->cfg.subagent_model, s->provider, ch->provider, sizeof(ch->provider), ch->model, sizeof(ch->model));
    if (ovr_m) { ch->lora_override[0] = '\0'; snprintf(ch->effective_model, sizeof(ch->effective_model), "%s", ch->model); ch->active_lora[0] = '\0'; } else bs_harness_cache_ui(ch);
    agent_refresh_route(ch);
    if (re && *re) snprintf(ch->effort, sizeof(ch->effort), "%s", re);
    else if (s->cfg.subagent_effort && *s->cfg.subagent_effort && s->cfg.subagent_effort_mode && !strcmp(s->cfg.subagent_effort_mode, "fixed"))
        snprintf(ch->effort, sizeof(ch->effort), "%s", s->cfg.subagent_effort);
    it->child = ch;
}

void bs_agent_run_subagent_batch(AgentSession *s, SubagentCallReq *reqs, size_t n) {
    if (!s || !reqs || n == 0) return;
    if (bs_agent_is_cancelled(s) && !parent_bg_req(s)) {
        for (size_t i = 0; i < n; i++) { reqs[i].rc = -1; buf_clear(&reqs[i].out); buf_puts(&reqs[i].out, "subagent error: INTERRUPTED"); }
        return;
    }
    SubPool *p = ensure_subpool(s);
    BgSub **batch = (BgSub **)calloc(n, sizeof(BgSub *)); if (!batch) abort();
    size_t n_valid = 0; Arena a; arena_init(&a, 2048);
    for (size_t i = 0; i < n; i++) {
        BgSub *it = (BgSub *)calloc(1, sizeof(*it)); if (!it) abort();
        it->pool = p; buf_init(&it->out); arena_reset(&a);
        const char *aj = (reqs[i].args_json && *reqs[i].args_json) ? reqs[i].args_json : "{}";
        Json *args = json_parse(&a, aj, strlen(aj), NULL, 0);
        if (!args || args->kind != J_OBJ) { it->done = true; it->rc = -1; buf_puts(&it->out, "subagent error: invalid JSON arguments"); }
        else {
            const char *pr = json_str(args, "prompt", json_str(args, "task", "")), *tk = json_str(args, "task", NULL);
            compact_oneline((tk && *tk) ? tk : pr, it->task_summary, sizeof(it->task_summary));
            if (pr && *pr) { it->prompt = bs_strdup(pr); it->valid = true; n_valid++; init_sub_child(s, it, json_str(args, "model", NULL), json_str(args, "effort", NULL)); }
            else { it->done = true; it->rc = -1; buf_puts(&it->out, json_str(args, "action", NULL) ? "subagent only spawns tasks (prompt/task required); background subagents deliver results automatically — do not poll" : "subagent error: missing prompt"); }
        }
        batch[i] = it;
    }
    arena_free(&a);
    pthread_mutex_lock(&p->mu); p->worker_cap = subagent_worker_cap(s);
    for (size_t i = 0; i < n; i++) {
        BgSub *it = batch[i]; it->sub_index = (size_t)(++p->next_sub_num);
        assign_unique_pool_id(p, reqs[i].tc_id, it->sub_index, it->tc_id, sizeof(it->tc_id));
        if (p->n_items == p->cap_items) { p->cap_items = p->cap_items ? p->cap_items * 2 : 8; p->items = (BgSub **)realloc(p->items, p->cap_items * sizeof(BgSub *)); if (!p->items) abort(); }
        p->items[p->n_items++] = it;
        if (!it->done) __atomic_fetch_add(&p->active_subs, 1, __ATOMIC_ACQ_REL);
        else __atomic_fetch_add(&p->undelivered_done, 1, __ATOMIC_ACQ_REL);
    }
    size_t total_subs = p->n_items; pthread_mutex_unlock(&p->mu);
    for (size_t i = 0; i < n; i++) {
        Buf jb; buf_init(&jb); buf_push_c(&jb, '{'); bs_jkv_str(&jb, false, "id", batch[i]->tc_id);
        buf_printf(&jb, ",\"index\":%zu,\"total\":%zu", batch[i]->sub_index, total_subs);
        bs_jkv_str(&jb, true, "task", batch[i]->task_summary); buf_push_c(&jb, '}');
        bs_agent_emit_ev(s, "subagent_start", jb.data, batch[i]->tc_id, NULL, true); buf_free(&jb);
        if (!batch[i]->valid) bs_agent_emit_ev(s, "subagent_end", batch[i]->out.data, batch[i]->tc_id, NULL, false);
    }
    bool hard_cancelled = false;
    if (n_valid > 0) { pthread_mutex_lock(&p->mu); subpool_pump_locked(p); (void)subpool_wait_locked(s, p, batch, n, &hard_cancelled); pthread_mutex_unlock(&p->mu); }
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < n; i++) {
        BgSub *it = batch[i]; buf_clear(&reqs[i].out);
        if (it->done) {
            if (!it->delivered) { it->delivered = true; __atomic_fetch_sub(&p->undelivered_done, 1, __ATOMIC_ACQ_REL); }
            if (it->any_declined) s->any_declined = true;
            s->total_in += it->total_in; s->total_out += it->total_out; reqs[i].rc = it->rc;
            if (it->user_stopped) buf_printf(&reqs[i].out, "[Subagent #%zu (%s) stopped by user: %s]", it->sub_index, it->tc_id, k_sub_stopped);
            else if (it->out.len) buf_push(&reqs[i].out, it->out.data, it->out.len);
        } else if (hard_cancelled) { it->delivered = true; reqs[i].rc = -1; buf_puts(&reqs[i].out, "[cancelled by user]"); }
        else {
            reqs[i].rc = 0; buf_puts(&reqs[i].out, "{\"status\":\"running_in_background\",\"id\":"); bs_jstr(&reqs[i].out, it->tc_id);
            buf_printf(&reqs[i].out, ",\"subagent\":%zu,\"note\":\"Subagent #%zu is running in background. You will receive its full result automatically as soon as it finishes. Continue other work or finish your message without calling timer/polling — you will be woken immediately when it completes.\"}", it->sub_index, it->sub_index);
        }
    }
    pthread_mutex_unlock(&p->mu);
    subpool_join(p, false); free(batch);
}

int bs_agent_run_subagent_one(AgentSession *s, const char *tc_id, const char *args_json, Buf *out) {
    if (!s || !out) return -1;
    char auto_id[32]; const char *eff_id = tc_id;
    if (!eff_id || !*eff_id) { pthread_mutex_lock(&g_sub_seq_mu); uint64_t seq = ++g_sub_seq; pthread_mutex_unlock(&g_sub_seq_mu); snprintf(auto_id, sizeof(auto_id), "sub_%llu", (unsigned long long)seq); eff_id = auto_id; }
    SubagentCallReq req = { .tc_id = eff_id, .args_json = args_json ? args_json : "{}" }; buf_init(&req.out);
    bs_agent_run_subagent_batch(s, &req, 1);
    buf_clear(out); if (req.out.len) buf_push(out, req.out.data, req.out.len);
    buf_free(&req.out); return req.rc;
}

typedef struct { Arena *a; Json *header, *events; } ExportCollect;
static int collect_events_cb(const char *line, size_t len, void *vctx) {
    ExportCollect *ec = (ExportCollect *)vctx; Json *val = json_parse(ec->a, line, len, NULL, 0);
    if (!val || val->kind != J_OBJ) return 0;
    if (!ec->header && ec->events->u.arr.len == 0 && !strcmp(json_str(val, "type", ""), "session")) ec->header = val;
    else json_arr_push(ec->a, ec->events, val);
    return 0;
}

int session_export(const char *id, const char *cwd, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (bs_sess_resolve(id, cwd, &meta) != 0) return -1;
    Arena a; arena_init(&a, 16384); ExportCollect ec = { &a, NULL, json_new_arr(&a) };
    if (session_stream_events(meta.file, collect_events_cb, &ec) < 0) { arena_free(&a); return -1; }
    if (!ec.header) ec.header = json_new_obj(&a);
    if (as_json) {
        Json *root = json_new_obj(&a); json_obj_set(&a, root, "header", ec.header); json_obj_set(&a, root, "events", ec.events);
        json_write(out, root); buf_push_c(out, '\n'); arena_free(&a); return 0;
    }
    char started[64] = ""; const Json *cv = json_get(ec.header, "createdAt"), *last_queue = NULL;
    if (cv && cv->kind == J_NUM) { time_t sec = (time_t)(cv->u.num / 1000.0); struct tm ltm; if (localtime_r(&sec, &ltm)) strftime(started, sizeof(started), "%Y-%m-%d %H:%M:%S %Z", &ltm); }
    else if (cv && cv->kind == J_STR && cv->u.str.s) snprintf(started, sizeof(started), "%s", cv->u.str.s);
    buf_printf(out, "# %s\n\n- session: %s\n- cwd: %s\n- started: %s\n\n", meta.title, meta.id, meta.cwd, started);
    Buf tmp; buf_init(&tmp);
    for (size_t i = 0; i < ec.events->u.arr.len; i++) {
        const Json *ev = ec.events->u.arr.items[i], *d = json_get(ev, "data"); const char *tp = json_str(ev, "type", "");
        if (!d) continue;
        if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(d, "source"), "kind", ""), "user") && json_get(d, "content")) {
            buf_clear(&tmp); bs_sess_text_of_json(json_get(d, "content"), &tmp);
            buf_printf(out, "## User\n\n%s\n\n", tmp.data && *tmp.data ? tmp.data : "[attached media]");
        } else if (!strcmp(tp, "assistant/message")) {
            const Json *msg = json_get(d, "message"), *c = json_get(msg, "content"), *pf = json_get(d, "perf"); if (!c) continue;
            buf_clear(&tmp); bs_sess_text_of_json(c, &tmp); if (tmp.data) trim_ascii(tmp.data);
            if (tmp.data && *tmp.data) {
                const char *mdl = json_str(json_get(msg, "source"), "model", ""); char pstr[64] = "";
                if (pf && pf->kind == J_OBJ) { double tps = json_num(pf, "tokPerSec", 0.0), tt = json_num(pf, "ttftMs", 0.0); if (tps > 0.0 || tt > 0.0) snprintf(pstr, sizeof(pstr), " [%.0f tok/s, TTFT %.0fms]", tps, tt); }
                buf_printf(out, *mdl ? "## Assistant (%s)%s\n\n%s\n\n" : "## Assistant%s%s\n\n%s\n\n", *mdl ? mdl : "", pstr, tmp.data);
            }
            for (size_t j = 0; c->kind == J_ARR && j < c->u.arr.len; j++) {
                const Json *it = c->u.arr.items[j]; const char *ct = json_str(it, "type", "");
                if (strcmp(ct, "toolCall") && strcmp(ct, "tool_call")) continue;
                const char *tname = json_str(it, "name", ""); if (!*tname) tname = json_str(it, "toolName", "tool");
                const Json *args = json_get(it, "arguments"); if (!args) args = json_get(it, "input");
                buf_clear(&tmp); if (args) json_write(&tmp, args); else buf_puts(&tmp, "{}");
                buf_printf(out, "### Tool call: %s\n\n```json\n%.*s\n```\n\n", tname, (int)((tmp.data && tmp.len > 4000) ? bs_utf8_trunc_len(tmp.data, 4000) : tmp.len), tmp.data ? tmp.data : "");
            }
        } else if (!strcmp(tp, "tool/result") && json_get(d, "message")) {
            const Json *msg = json_get(d, "message"); buf_clear(&tmp); bs_sess_text_of_json(json_get(msg, "content"), &tmp);
            buf_printf(out, "### Tool result%s\n\n```\n%.*s\n```\n\n", json_bool(msg, "isError", false) ? " (error)" : "", (int)((tmp.data && tmp.len > 4000) ? bs_utf8_trunc_len(tmp.data, 4000) : tmp.len), tmp.data ? tmp.data : "");
        } else if (!strcmp(tp, "turn/end")) {
            const Json *rsn = json_get(d, "reason");
            if (strcmp(json_str(rsn, "kind", "completed"), "completed"))
                buf_printf(out, "> **Error (turn %lld):** %s\n\n", (long long)json_i64(d, "turn", 0), json_str(rsn, "message", json_str(rsn, "code", "Turn ended with an error")));
        } else if (!strcmp(tp, "turn/error")) buf_printf(out, "> **Error:** %s\n\n", json_str(d, "message", json_str(d, "error", "Turn ended with an error")));
        else if (!strcmp(tp, "session/queue")) last_queue = json_get(d, "items");
    }
    if (last_queue && last_queue->kind == J_ARR && last_queue->u.arr.len > 0) {
        buf_puts(out, "## Queued\n\n");
        for (size_t i = 0; i < last_queue->u.arr.len; i++) if (last_queue->u.arr.items[i] && last_queue->u.arr.items[i]->kind == J_STR && last_queue->u.arr.items[i]->u.str.s[0]) buf_printf(out, "- %s\n", last_queue->u.arr.items[i]->u.str.s);
        buf_push_c(out, '\n');
    }
    buf_free(&tmp); arena_free(&a); return 0;
}
