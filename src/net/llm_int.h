#ifndef BS_LLM_INT_H
#define BS_LLM_INT_H

#include "bs.h"

typedef struct {
    int block_idx;
    size_t tc_idx;
    Buf args;
} AnthMap;

typedef struct {
    bool is_anthropic;
    bool has_server_ttft;
    bool has_server_tps;
    Arena arena;
    double start_mono_ms;
    double first_tok_mono_ms;
    uint64_t tokens_seen;
    Buf text_tail;
    Buf think_tail;
    AnthMap *amap;
    size_t n_amap;
    size_t cap_amap;
    llm_delta_cb delta_cb;
    void *delta_ctx;
    ChatResponse *out;
} SseCtx;

void llm_arena_reset(Arena *a);
double llm_mono_ms(void);
int llm_sse_event_cb(const char *event_name, const char *data, size_t len, void *ctx);

#endif
