#ifndef CS_LLM_H
#define CS_LLM_H

#include "cs_audio_mcp.h"
#include "cs_common.h"

#define CS_LLM_MAX_HIST 12 /* 6 user/assistant pairs */

typedef struct {
    char *role;
    char *content;
    int64_t ts_ms;
} cs_hist_msg;

typedef struct {
    const cs_config *cfg;
    const cs_mcp_registry *mcp;
    cs_hist_msg hist[CS_LLM_MAX_HIST];
    int hist_count;
} cs_llm;

typedef void (*cs_llm_delta_cb)(const char *delta, void *ctx);

typedef struct {
    int ok;
    int cancelled;
    int end_dialog;
    cs_buf full_reply;
    char err[256];
} cs_llm_result;

void cs_llm_init(cs_llm *l, const cs_config *cfg, const cs_mcp_registry *mcp);
void cs_llm_destroy(cs_llm *l);
void cs_llm_clear_history(cs_llm *l);

int cs_llm_stream_reply(cs_llm *l,
                        const char *user_text,
                        volatile sig_atomic_t *cancel,
                        cs_llm_delta_cb on_delta, void *cb_ctx,
                        cs_llm_result *out);

int cs_llm_check(const cs_config *cfg, char *err, size_t err_cap);

#endif /* CS_LLM_H */
