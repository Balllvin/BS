#include "agent_int.h"

#define SCREENSHOT_ATTACH_TEXT "[screen screenshot attached]"
#define SCREENSHOT_MSG_PREFIX "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[screen screenshot attached]\""

static void *xrealloc(void *p, size_t sz) {
    void *np = realloc(p, sz);
    if (!np) abort();
    return np;
}

void bs_agent_history_push(AgentSession *s, const char *json_msg) {
    if (!s || !json_msg) return;
    if (s->n_history == s->cap_history) {
        s->cap_history = s->cap_history ? s->cap_history * 2 : 32;
        s->history = (char **)xrealloc(s->history, s->cap_history * sizeof(char *));
    }
    s->history[s->n_history++] = bs_strdup(json_msg);
}

void bs_agent_history_clear(AgentSession *s) {
    for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history);
    s->history = NULL; s->n_history = 0; s->cap_history = 0;
}

size_t bs_agent_estimate_history_tokens(const AgentSession *s) {
    size_t chars = 0;
    for (size_t i = 0; i < s->n_history; i++) chars += strlen(s->history[i]);
    return chars / 4;
}

void bs_agent_evict_turn_blobs(AgentSession *s, const char *prompt, char *user_msg_ptr,
                               size_t n_imgs, char **transient_imgs, size_t n_transient_imgs) {
    if (n_imgs > 0 && user_msg_ptr) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == user_msg_ptr) {
                Buf slim; buf_init(&slim);
                buf_puts(&slim, "{\"role\":\"user\",\"content\":");
                bs_agent_jstr_q(&slim, prompt, strlen(prompt));
                buf_push_c(&slim, '}');
                free(s->history[hi]);
                s->history[hi] = buf_take(&slim, NULL);
                break;
            }
        }
    }
    size_t pfx_len = strlen(SCREENSHOT_MSG_PREFIX);
    for (size_t ti = 0; ti < n_transient_imgs; ti++) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == transient_imgs[ti] &&
                !strncmp(s->history[hi], SCREENSHOT_MSG_PREFIX, pfx_len)) {
                free(s->history[hi]);
                s->history[hi] = bs_strdup("{\"role\":\"user\",\"content\":\"" SCREENSHOT_ATTACH_TEXT "\"}");
                break;
            }
        }
    }
    free(transient_imgs);
}

int agent_compact(AgentSession *s) {
    if (!s || s->n_history <= 4) return 0;
    size_t keep = 4, cut = s->n_history - keep;
    Buf sum_prompt; buf_init(&sum_prompt);
    buf_puts(&sum_prompt, "Summarize this conversation concisely, preserving key files, decisions, commands, and errors:\n");
    for (size_t i = 0; i < cut; i++) {
        size_t l = strlen(s->history[i]);
        if (l > 1200) l = 1200;
        buf_push(&sum_prompt, s->history[i], l);
        buf_push_c(&sum_prompt, '\n');
    }
    Buf user_j; buf_init(&user_j);
    buf_puts(&user_j, "{\"role\":\"user\",\"content\":");
    bs_agent_jstr_q(&user_j, sum_prompt.data, sum_prompt.len);
    buf_push_c(&user_j, '}');
    buf_free(&sum_prompt);

    char *msgs[1] = { user_j.data };
    char *key = get_api_key(&s->cfg, s->provider);
    const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(s->provider);
    ChatResponse resp;
    const char *comp_key = (s->active_pin[0] && s->active_token[0]) ? s->active_token : key;
    int rc = llm_stream_chat(&s->cfg, s->provider, s->model, s->active_base_url, comp_key, api,
                             s->active_pin[0] ? s->active_pin : NULL,
                             "You are a concise summarizer.", msgs, 1, NULL, "", "",
                             s->tctx.cancel_flag, NULL, NULL, &resp);
    free(key); buf_free(&user_j);

    Buf summary; buf_init(&summary);
    if (rc == 0 && resp.text.len) buf_push(&summary, resp.text.data, resp.text.len);
    else buf_printf(&summary, "Compacted %zu earlier messages in %s.", cut, s->tctx.cwd);
    chat_response_free(&resp);

    Buf new_first; buf_init(&new_first);
    buf_puts(&new_first, "{\"role\":\"user\",\"content\":");
    Buf wrapped; buf_init(&wrapped);
    buf_printf(&wrapped, "[Compacted context]\n%s", summary.data);
    bs_agent_jstr_q(&new_first, wrapped.data, wrapped.len);
    buf_push_c(&new_first, '}');
    buf_free(&wrapped);

    for (size_t i = 0; i < cut; i++) free(s->history[i]);
    s->history[0] = buf_take(&new_first, NULL);
    memmove(&s->history[1], &s->history[cut], keep * sizeof(char *));
    s->n_history = 1 + keep;

    Buf evd; buf_init(&evd);
    buf_puts(&evd, "{\"summary\":");
    bs_agent_jstr_q(&evd, summary.data, summary.len);
    buf_push_c(&evd, '}');
    bs_agent_append_session_str(s, "session/compact", evd.data);
    buf_free(&evd); buf_free(&summary);
    return 0;
}
