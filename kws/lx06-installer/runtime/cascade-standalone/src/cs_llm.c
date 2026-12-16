#define _GNU_SOURCE
#include "cs_llm.h"
#include "cs_tls.h"

#define XZ_JSON_MAX_TOKENS 4096
#include "../../doubao/src/json.h"

#define MAX_TOOL_CALLS 4
#define MAX_TOOL_ROUNDS 3

typedef struct {
    char id[96];
    char name[96];
    cs_buf args;
    int active;
} sse_tool_call;

typedef struct {
    cs_buf line_buf;
    cs_buf reply_acc;
    sse_tool_call calls[MAX_TOOL_CALLS];
    int call_count;
    cs_llm_delta_cb on_delta;
    void *cb_ctx;
    volatile sig_atomic_t *cancel;
    int done_seen;
} sse_parse_ctx;

void cs_llm_init(cs_llm *l, const cs_config *cfg, const cs_mcp_registry *mcp) {
    memset(l, 0, sizeof(*l));
    l->cfg = cfg;
    l->mcp = mcp;
}

void cs_llm_clear_history(cs_llm *l) {
    for (int i = 0; i < l->hist_count; ++i) {
        free(l->hist[i].role);
        free(l->hist[i].content);
    }
    l->hist_count = 0;
}

void cs_llm_destroy(cs_llm *l) {
    if (!l) return;
    cs_llm_clear_history(l);
}

static void prune_history(cs_llm *l) {
    int64_t now = cs_now_ms();
    int ttl_ms = (l->cfg->history_ttl_sec > 0 ? l->cfg->history_ttl_sec : 300) * 1000;
    int max_msgs = (l->cfg->max_history_turns > 0 ? l->cfg->max_history_turns : 6) * 2;
    if (max_msgs > CS_LLM_MAX_HIST) max_msgs = CS_LLM_MAX_HIST;
    int max_chars = l->cfg->max_history_chars > 0 ? l->cfg->max_history_chars : 2000;

    /* Drop expired pairs from front */
    while (l->hist_count > 0 && (now - l->hist[0].ts_ms) > ttl_ms) {
        free(l->hist[0].role);
        free(l->hist[0].content);
        memmove(&l->hist[0], &l->hist[1], (size_t)(l->hist_count - 1) * sizeof(cs_hist_msg));
        l->hist_count--;
    }

    while (l->hist_count > max_msgs) {
        free(l->hist[0].role);
        free(l->hist[0].content);
        memmove(&l->hist[0], &l->hist[1], (size_t)(l->hist_count - 1) * sizeof(cs_hist_msg));
        l->hist_count--;
    }

    size_t total = 0;
    for (int i = 0; i < l->hist_count; ++i) total += strlen(l->hist[i].content);
    while (l->hist_count >= 2 && total > (size_t)max_chars) {
        total -= strlen(l->hist[0].content);
        free(l->hist[0].role);
        free(l->hist[0].content);
        memmove(&l->hist[0], &l->hist[1], (size_t)(l->hist_count - 1) * sizeof(cs_hist_msg));
        l->hist_count--;
    }
}

static void append_history(cs_llm *l, const char *role, const char *content) {
    if (!role || !content || !*content) return;
    if (l->hist_count >= CS_LLM_MAX_HIST) {
        free(l->hist[0].role);
        free(l->hist[0].content);
        memmove(&l->hist[0], &l->hist[1], (size_t)(l->hist_count - 1) * sizeof(cs_hist_msg));
        l->hist_count--;
    }
    l->hist[l->hist_count].role = strdup(role);
    l->hist[l->hist_count].content = strdup(content);
    l->hist[l->hist_count].ts_ms = cs_now_ms();
    if (l->hist[l->hist_count].role && l->hist[l->hist_count].content) {
        l->hist_count++;
    } else {
        free(l->hist[l->hist_count].role);
        free(l->hist[l->hist_count].content);
    }
}

/* Build OpenAI tools JSON array: ONLY volume_control + local LX06 MCP tools
 * (built-in weather/web_search tools are intentionally omitted). */
static void append_tools_json(cs_buf *b, const cs_mcp_registry *mcp) {
    cs_buf_puts(b, ",\"tools\":[");
    /* 1. Built-in device volume_control */
    cs_buf_puts(b,
                "{\"type\":\"function\",\"function\":{"
                "\"name\":\"volume_control\","
                "\"description\":\"调节音箱音量（调大/调小/查询或设置音量）。仅在用户明确要求调节音量时调用；未指定具体数值时使用 operation=adjust 步进调节，除非用户明确说出具体百分比或最大/最小，严禁直接设为 100 或 0。\","
                "\"parameters\":{\"type\":\"object\",\"properties\":{"
                "\"operation\":{\"type\":\"string\",\"enum\":[\"adjust\",\"set\",\"get\"]},"
                "\"direction\":{\"type\":\"string\",\"enum\":[\"up\",\"down\"]},"
                "\"value\":{\"type\":\"string\"}}}}}");

    if (mcp) {
        for (int i = 0; i < mcp->count; ++i) {
            const cs_mcp_entry *e = &mcp->entries[i];
            if (e->kind == CS_MCP_HOME) {
                cs_buf_puts(b,
                            ",{\"type\":\"function\",\"function\":{"
                            "\"name\":\"mijia_control\","
                            "\"description\":\"控制米家智能家居设备或查询设备状态与室内温湿度（开关灯、空调、窗帘、插座、情景模式等）。控制类操作每轮只调用一次、禁止重复调用；查询时等待返回结果再回答。\","
                            "\"parameters\":{\"type\":\"object\",\"properties\":{"
                            "\"action\":{\"type\":\"string\",\"description\":\"动作类型，自然语言控制默认 native\"},"
                            "\"device\":{\"type\":\"string\",\"description\":\"设备或房间名称\"},"
                            "\"value\":{\"type\":\"string\",\"description\":\"目标值或完整控制指令\"},"
                            "\"command\":{\"type\":\"string\",\"description\":\"自然语言控制指令，如打开客厅灯\"},"
                            "\"utterance\":{\"type\":\"string\",\"description\":\"用户完整原话\"}}}}}");
            } else if (e->kind == CS_MCP_MUSIC) {
                cs_buf_puts(b,
                            ",{\"type\":\"function\",\"function\":{"
                            "\"name\":\"music_control\","
                            "\"description\":\"控制音箱本地在线音乐播放（点歌、随便播放、随机播放、暂停、继续、上一首、下一首、停止）。播放、我要听、来一首等点歌请求必须调用本工具，不要使用网络搜索查歌名。\","
                            "\"parameters\":{\"type\":\"object\",\"properties\":{"
                            "\"action\":{\"type\":\"string\",\"enum\":[\"play\",\"pause\",\"resume\",\"next\",\"previous\",\"replay\",\"stop\"]},"
                            "\"query\":{\"type\":\"string\",\"description\":\"歌名、歌手或风格关键词（随便播放/随机播放可填随机播放或留空）\"}},"
                            "\"required\":[\"action\"]}}}");
            } else if (e->kind == CS_MCP_GENERIC) {
                cs_buf_puts(b, ",{\"type\":\"function\",\"function\":{\"name\":");
                cs_buf_append_json_str(b, e->openai_name);
                cs_buf_puts(b, ",\"description\":");
                cs_buf_append_json_str(b, e->description[0] ? e->description : e->tool_name);
                cs_buf_puts(b,
                            ",\"parameters\":{\"type\":\"object\",\"properties\":{"
                            "\"query\":{\"type\":\"string\",\"description\":\"查询内容或参数\"},"
                            "\"utterance\":{\"type\":\"string\",\"description\":\"用户原话\"}}}}}");
            }
        }
    }
    cs_buf_putc(b, ']');
}

static void format_time_prefix(char *out, size_t cap) {
    static const char *const kWday[7] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
    };
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    int wd = (t.tm_wday >= 0 && t.tm_wday < 7) ? t.tm_wday : 0;
    snprintf(out, cap, "【当前时间：%04d-%02d-%02d %s %02d:%02d】",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, kWday[wd], t.tm_hour, t.tm_min);
}

static void handle_sse_line(sse_parse_ctx *ctx, const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) --len;
    if (len < 5 || memcmp(line, "data:", 5) != 0) return;
    const char *p = line + 5;
    size_t plen = len - 5;
    while (plen > 0 && (*p == ' ' || *p == '\t')) { ++p; --plen; }
    if (plen == 0) return;
    if (plen == 6 && memcmp(p, "[DONE]", 6) == 0) {
        ctx->done_seen = 1;
        return;
    }

    xz_json_doc *doc = (xz_json_doc *)calloc(1, sizeof(*doc));
    if (!doc) return;
    if (xz_json_parse(doc, p, plen) == 0) {
        int choices = xz_json_object_get(doc, 0, "choices");
        if (choices >= 0 && doc->tokens[choices].type == XZ_JSON_ARRAY) {
            int first = doc->tokens[choices].first_child;
            if (first >= 0 && doc->tokens[first].type == XZ_JSON_OBJECT) {
                int delta = xz_json_object_get(doc, first, "delta");
                if (delta >= 0 && doc->tokens[delta].type == XZ_JSON_OBJECT) {
                    /* 1. Text content delta */
                    char content[2048];
                    if (xz_json_get_string(doc, delta, "content", content, sizeof(content)) == 0 &&
                        content[0]) {
                        cs_buf_puts(&ctx->reply_acc, content);
                        if (ctx->on_delta) ctx->on_delta(content, ctx->cb_ctx);
                    }
                    /* 2. Tool calls delta */
                    int tcs = xz_json_object_get(doc, delta, "tool_calls");
                    if (tcs >= 0 && doc->tokens[tcs].type == XZ_JSON_ARRAY) {
                        for (int tc = doc->tokens[tcs].first_child; tc >= 0;
                             tc = doc->tokens[tc].next_sibling) {
                            if (doc->tokens[tc].type != XZ_JSON_OBJECT) continue;
                            int idx = 0;
                            (void)xz_json_get_int(doc, tc, "index", &idx);
                            if (idx < 0 || idx >= MAX_TOOL_CALLS) continue;
                            sse_tool_call *slot = &ctx->calls[idx];
                            if (!slot->active) {
                                slot->active = 1;
                                cs_buf_init(&slot->args);
                                if (idx + 1 > ctx->call_count) ctx->call_count = idx + 1;
                            }
                            char id_buf[96];
                            if (xz_json_get_string(doc, tc, "id", id_buf, sizeof(id_buf)) == 0 && id_buf[0]) {
                                snprintf(slot->id, sizeof(slot->id), "%s", id_buf);
                            }
                            int fn = xz_json_object_get(doc, tc, "function");
                            if (fn >= 0 && doc->tokens[fn].type == XZ_JSON_OBJECT) {
                                char fname[96], fargs[1024];
                                if (xz_json_get_string(doc, fn, "name", fname, sizeof(fname)) == 0 && fname[0]) {
                                    snprintf(slot->name, sizeof(slot->name), "%s", fname);
                                }
                                if (xz_json_get_string(doc, fn, "arguments", fargs, sizeof(fargs)) == 0 && fargs[0]) {
                                    cs_buf_puts(&slot->args, fargs);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    free(doc);
}

static int sse_chunk_cb(const uint8_t *data, size_t len, void *vctx) {
    sse_parse_ctx *ctx = (sse_parse_ctx *)vctx;
    if (ctx->cancel && *ctx->cancel) return -1;
    if (cs_buf_append(&ctx->line_buf, data, len) != 0) return -1;

    size_t start = 0;
    for (size_t i = 0; i < ctx->line_buf.len; ++i) {
        if (ctx->line_buf.data[i] == '\n') {
            handle_sse_line(ctx, ctx->line_buf.data + start, i - start + 1);
            start = i + 1;
        }
    }
    if (start > 0) {
        size_t rem = ctx->line_buf.len - start;
        if (rem > 0) memmove(ctx->line_buf.data, ctx->line_buf.data + start, rem);
        ctx->line_buf.len = rem;
        ctx->line_buf.data[rem] = '\0';
    }
    return ctx->done_seen ? -1 : 0;
}

/* Return a prefix length <= max_bytes that never splits a UTF-8 codepoint. */
static size_t utf8_safe_prefix_len(const char *s, size_t max_bytes) {
    if (!s) return 0;
    size_t len = strlen(s);
    if (len <= max_bytes) return len;
    size_t n = max_bytes;
    while (n > 0 && (((unsigned char)s[n]) & 0xC0u) == 0x80u) {
        --n;
    }
    return n;
}

static void describe_tool_call(const char *name, const char *args_json,
                               char *out, size_t cap) {
    char a[128] = "", b[128] = "", c[128] = "";
    xz_json_doc *d = (xz_json_doc *)calloc(1, sizeof(*d));
    int ok = (d && args_json && *args_json && xz_json_parse(d, args_json, strlen(args_json)) == 0);
    if (strcmp(name, "mijia_control") == 0) {
        if (ok) {
            if (xz_json_get_string(d, 0, "value", a, sizeof(a)) != 0 || !a[0])
                (void)xz_json_get_string(d, 0, "command", a, sizeof(a));
            (void)xz_json_get_string(d, 0, "device", b, sizeof(b));
        }
        if (a[0]) snprintf(out, cap, "米家控制：%s", a);
        else if (b[0]) snprintf(out, cap, "米家控制：%s", b);
        else snprintf(out, cap, "米家控制");
    } else if (strcmp(name, "music_control") == 0) {
        if (ok) {
            (void)xz_json_get_string(d, 0, "action", a, sizeof(a));
            (void)xz_json_get_string(d, 0, "query", b, sizeof(b));
        }
        if (b[0]) snprintf(out, cap, "音乐控制：%s %s", a[0] ? a : "play", b);
        else snprintf(out, cap, "音乐控制：%s", a[0] ? a : "play");
    } else if (strcmp(name, "volume_control") == 0) {
        if (ok) {
            (void)xz_json_get_string(d, 0, "direction", a, sizeof(a));
            (void)xz_json_get_string(d, 0, "value", b, sizeof(b));
        }
        if (strcmp(a, "down") == 0) snprintf(out, cap, "音量控制：调小");
        else if (strcmp(a, "up") == 0) snprintf(out, cap, "音量控制：调大");
        else if (b[0]) snprintf(out, cap, "音量控制：%s", b);
        else snprintf(out, cap, "音量控制");
    } else if (strcmp(name, "self_news_search") == 0) {
        if (ok) {
            if (xz_json_get_string(d, 0, "query", a, sizeof(a)) != 0 || !a[0])
                (void)xz_json_get_string(d, 0, "utterance", a, sizeof(a));
        }
        if (a[0]) snprintf(out, cap, "网络搜索：%s", a);
        else snprintf(out, cap, "网络搜索");
    } else if (strcmp(name, "self_story_playback") == 0) {
        if (ok) {
            if (xz_json_get_string(d, 0, "query", a, sizeof(a)) != 0 || !a[0])
                (void)xz_json_get_string(d, 0, "utterance", a, sizeof(a));
        }
        if (a[0]) snprintf(out, cap, "儿童故事：%s", a);
        else snprintf(out, cap, "儿童故事");
    } else {
        if (ok) {
            if (xz_json_get_string(d, 0, "query", c, sizeof(c)) != 0 || !c[0])
                (void)xz_json_get_string(d, 0, "utterance", c, sizeof(c));
        }
        if (c[0]) snprintf(out, cap, "%s：%s", name, c);
        else snprintf(out, cap, "%s", name);
    }
    free(d);
}

static void build_chat_url(const char *base_url, char *out, size_t cap) {
    if (cap == 0) return;
    if (strstr(base_url, "/chat/completions")) {
        snprintf(out, cap, "%.*s", (int)(cap - 1), base_url);
        return;
    }
    size_t l = strlen(base_url);
    while (l > 0 && base_url[l - 1] == '/') --l;
    const char *suffix = "/chat/completions";
    size_t slen = strlen(suffix);
    size_t max_base = (cap > slen + 1) ? (cap - slen - 1) : 0;
    if (l > max_base) l = max_base;
    memcpy(out, base_url, l);
    size_t copy_s = (cap - 1 - l < slen) ? (cap - 1 - l) : slen;
    memcpy(out + l, suffix, copy_s);
    out[l + copy_s] = '\0';
}

int cs_llm_stream_reply(cs_llm *l,
                        const char *user_text,
                        volatile sig_atomic_t *cancel,
                        cs_llm_delta_cb on_delta, void *cb_ctx,
                        cs_llm_result *out) {
    memset(out, 0, sizeof(*out));
    cs_buf_init(&out->full_reply);
    if (!l || !user_text || !*user_text) return -1;

    prune_history(l);

    char time_prefix[96];
    format_time_prefix(time_prefix, sizeof(time_prefix));
    cs_buf user_with_time;
    cs_buf_init(&user_with_time);
    cs_buf_printf(&user_with_time, "%s%s", time_prefix, user_text);

    /* Accumulate intermediate tool-call turns for this user message only */
    cs_buf extra_msgs;
    cs_buf_init(&extra_msgs);

    char url[600];
    build_chat_url(l->cfg->llm_base_url, url, sizeof(url));
    char auth[384];
    snprintf(auth, sizeof(auth), "Bearer %s", l->cfg->llm_api_key);
    cs_header hdrs[2] = {
        {"Authorization", auth},
        {"Accept", "text/event-stream"},
    };

    const char *sys_prompt = l->cfg->system_prompt[0]
        ? l->cfg->system_prompt
        : "你是运行在小爱音箱上的语音助手。请用自然口语化的中文简洁回答，控制在1到3句话内，不要使用Markdown、列表符号或网址。若用户输入残缺或语义不明，不要猜测也不要调用任何控制工具，请直接礼貌反问确认。";

    int ok = 0;
    for (int round = 0; round <= MAX_TOOL_ROUNDS; ++round) {
        if (cancel && *cancel) {
            out->cancelled = 1;
            snprintf(out->err, sizeof(out->err), "cancelled");
            break;
        }

        cs_buf body;
        cs_buf_init(&body);
        cs_buf_puts(&body, "{\"model\":");
        cs_buf_append_json_str(&body, l->cfg->llm_model);
        cs_buf_puts(&body, ",\"stream\":true,\"messages\":[{\"role\":\"system\",\"content\":");
        cs_buf_append_json_str(&body, sys_prompt);
        cs_buf_putc(&body, '}');

        for (int i = 0; i < l->hist_count; ++i) {
            cs_buf_puts(&body, ",{\"role\":");
            cs_buf_append_json_str(&body, l->hist[i].role);
            cs_buf_puts(&body, ",\"content\":");
            cs_buf_append_json_str(&body, l->hist[i].content);
            cs_buf_putc(&body, '}');
        }

        cs_buf_puts(&body, ",{\"role\":\"user\",\"content\":");
        cs_buf_append_json_str(&body, user_with_time.data ? user_with_time.data : user_text);
        cs_buf_putc(&body, '}');

        if (extra_msgs.len > 0) {
            cs_buf_append(&body, extra_msgs.data, extra_msgs.len);
        }
        cs_buf_putc(&body, ']');

        if (round < MAX_TOOL_ROUNDS) {
            append_tools_json(&body, l->mcp);
        }

        /* Merge extra_body_json top-level fields if valid "{...}" */
        if (l->cfg->llm_extra_body[0] == '{') {
            size_t el = strlen(l->cfg->llm_extra_body);
            if (el > 2 && l->cfg->llm_extra_body[el - 1] == '}') {
                cs_buf_putc(&body, ',');
                cs_buf_append(&body, l->cfg->llm_extra_body + 1, el - 2);
            }
        }
        cs_buf_putc(&body, '}');

        sse_parse_ctx sctx;
        memset(&sctx, 0, sizeof(sctx));
        cs_buf_init(&sctx.line_buf);
        cs_buf_init(&sctx.reply_acc);
        sctx.on_delta = on_delta;
        sctx.cb_ctx = cb_ctx;
        sctx.cancel = cancel;

        cs_http_result hres;
        int rc = cs_http_post_stream(url, hdrs, 2, "application/json",
                                     body.data, body.len,
                                     l->cfg->llm_timeout_ms > 0 ? l->cfg->llm_timeout_ms : 20000,
                                     cancel, sse_chunk_cb, &sctx, &hres);
        cs_buf_free(&body);

        if (sctx.line_buf.len > 0) {
            handle_sse_line(&sctx, sctx.line_buf.data, sctx.line_buf.len);
        }

        int had_tools = 0;
        for (int i = 0; i < sctx.call_count; ++i) {
            if (sctx.calls[i].active && sctx.calls[i].name[0]) had_tools++;
        }

        if (hres.cancelled || (cancel && *cancel)) {
            out->cancelled = 1;
            snprintf(out->err, sizeof(out->err), "cancelled");
            cs_buf_free(&sctx.line_buf);
            cs_buf_free(&sctx.reply_acc);
            for (int i = 0; i < MAX_TOOL_CALLS; ++i) cs_buf_free(&sctx.calls[i].args);
            break;
        }
        if ((rc != 0 && !sctx.done_seen) || hres.status_code != 200) {
            snprintf(out->err, sizeof(out->err), "LLM HTTP %d %s", hres.status_code, hres.err);
            cs_buf_free(&sctx.line_buf);
            cs_buf_free(&sctx.reply_acc);
            for (int i = 0; i < MAX_TOOL_CALLS; ++i) cs_buf_free(&sctx.calls[i].args);
            break;
        }

        if (sctx.reply_acc.len > 0) {
            cs_buf_append(&out->full_reply, sctx.reply_acc.data, sctx.reply_acc.len);
        }

        if (had_tools == 0 || round == MAX_TOOL_ROUNDS) {
            ok = 1;
            cs_buf_free(&sctx.line_buf);
            cs_buf_free(&sctx.reply_acc);
            for (int i = 0; i < MAX_TOOL_CALLS; ++i) cs_buf_free(&sctx.calls[i].args);
            break;
        }

        /* Append assistant tool_calls message */
        cs_buf_puts(&extra_msgs, ",{\"role\":\"assistant\",\"content\":");
        if (sctx.reply_acc.len > 0) cs_buf_append_json_str(&extra_msgs, sctx.reply_acc.data);
        else cs_buf_puts(&extra_msgs, "null");
        cs_buf_puts(&extra_msgs, ",\"tool_calls\":[");
        int first_tc = 1;
        for (int i = 0; i < sctx.call_count; ++i) {
            sse_tool_call *tc = &sctx.calls[i];
            if (!tc->active || !tc->name[0]) continue;
            if (!tc->id[0]) snprintf(tc->id, sizeof(tc->id), "call_%d_%d", round, i);
            if (!first_tc) cs_buf_putc(&extra_msgs, ',');
            first_tc = 0;
            cs_buf_puts(&extra_msgs, "{\"id\":");
            cs_buf_append_json_str(&extra_msgs, tc->id);
            cs_buf_puts(&extra_msgs, ",\"type\":\"function\",\"function\":{\"name\":");
            cs_buf_append_json_str(&extra_msgs, tc->name);
            cs_buf_puts(&extra_msgs, ",\"arguments\":");
            cs_buf_append_json_str(&extra_msgs, tc->args.data ? tc->args.data : "{}");
            cs_buf_puts(&extra_msgs, "}}");
        }
        cs_buf_puts(&extra_msgs, "]}");

        /* Execute each local MCP tool and append tool result message */
        for (int i = 0; i < sctx.call_count; ++i) {
            sse_tool_call *tc = &sctx.calls[i];
            if (!tc->active || !tc->name[0]) continue;
            cs_buf targs;
            cs_buf_init(&targs);
            const char *raw_args = (tc->args.data && tc->args.len > 0) ? tc->args.data : "{}";
            /* Inject user_text as utterance fallback when omitted */
            if (strstr(raw_args, "\"utterance\"") == NULL && strlen(raw_args) >= 2 &&
                raw_args[strlen(raw_args) - 1] == '}') {
                cs_buf_append(&targs, raw_args, strlen(raw_args) - 1);
                if (strlen(raw_args) > 2) cs_buf_putc(&targs, ',');
                cs_buf_puts(&targs, "\"utterance\":");
                cs_buf_append_json_str(&targs, user_text);
                cs_buf_putc(&targs, '}');
            } else {
                cs_buf_puts(&targs, raw_args);
            }

            cs_buf tres;
            cs_buf_init(&tres);
            int ed = 0;
            char tdesc[192] = "";
            describe_tool_call(tc->name, targs.data ? targs.data : "{}", tdesc, sizeof(tdesc));
            cs_dialog_logf("工具", "正在调用 MCP：%s", tdesc);
            int mrc = cs_mcp_execute(l->mcp, l->cfg, tc->name, targs.data ? targs.data : "{}", &tres, &ed);
            if (ed) out->end_dialog = 1;
            if (mrc != 0 && tres.data && tres.data[0]) {
                cs_dialog_logf("警告", "MCP 返回：%s", tres.data);
            } else if (tres.data && tres.data[0]) {
                size_t log_n = utf8_safe_prefix_len(tres.data, 240u);
                cs_dialog_logf("工具", "MCP 完成：%s → %.*s%s", tdesc,
                               (int)log_n, tres.data,
                               tres.data[log_n] ? "..." : "");
            }

            cs_buf_puts(&extra_msgs, ",{\"role\":\"tool\",\"tool_call_id\":");
            cs_buf_append_json_str(&extra_msgs, tc->id);
            cs_buf_puts(&extra_msgs, ",\"content\":");
            cs_buf_append_json_str(&extra_msgs, tres.data ? tres.data : "");
            cs_buf_putc(&extra_msgs, '}');

            cs_buf_free(&tres);
            cs_buf_free(&targs);
        }

        cs_buf_free(&sctx.line_buf);
        cs_buf_free(&sctx.reply_acc);
        for (int i = 0; i < MAX_TOOL_CALLS; ++i) cs_buf_free(&sctx.calls[i].args);
    }

    cs_buf_free(&user_with_time);
    cs_buf_free(&extra_msgs);

    if (ok) {
        out->ok = 1;
        if (out->full_reply.len > 0) {
            append_history(l, "user", user_text);
            append_history(l, "assistant", out->full_reply.data);
        }
        return 0;
    }
    return -1;
}

int cs_llm_check(const cs_config *cfg, char *err, size_t err_cap) {
    if (!cfg->llm_base_url[0]) {
        snprintf(err, err_cap, "missing LLM Base URL");
        return 3;
    }
    if (!cfg->llm_api_key[0]) {
        snprintf(err, err_cap, "missing LLM API Key");
        return 3;
    }
    if (!cfg->llm_model[0]) {
        snprintf(err, err_cap, "missing LLM Model");
        return 3;
    }
    char url[600];
    build_chat_url(cfg->llm_base_url, url, sizeof(url));

    cs_buf body;
    cs_buf_init(&body);
    cs_buf_puts(&body, "{\"model\":");
    cs_buf_append_json_str(&body, cfg->llm_model);
    cs_buf_puts(&body, ",\"max_tokens\":1,\"stream\":false,\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}");

    char auth[384];
    snprintf(auth, sizeof(auth), "Bearer %s", cfg->llm_api_key);
    cs_header hdrs[1] = {{"Authorization", auth}};
    cs_http_result hres;
    int rc = cs_http_post_stream(url, hdrs, 1, "application/json",
                                 body.data, body.len, 8000, NULL, NULL, NULL, &hres);
    cs_buf_free(&body);

    if (hres.status_code == 401 || hres.status_code == 403) {
        snprintf(err, err_cap, "LLM auth rejected (HTTP %d)", hres.status_code);
        return 2;
    }
    if (rc != 0 || hres.status_code < 200 || hres.status_code >= 300) {
        snprintf(err, err_cap, "LLM check failed (HTTP %d %s)", hres.status_code, hres.err);
        return 4;
    }
    return 0;
}
