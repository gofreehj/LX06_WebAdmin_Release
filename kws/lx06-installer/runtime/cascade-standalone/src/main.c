/* LX06 Pure C11 Standalone Streaming Cascade Client (ASR + LLM + TTS + Local MCP)
 * Zero external link-time TLS/zlib dependencies (dlopen libssl/libcrypto/libz).
 * Weather and web_search built-in tools are intentionally omitted; use LX06 WebAdmin MCP scripts.
 */
#define _GNU_SOURCE
#include "cs_asr.h"
#include "cs_audio_mcp.h"
#include "cs_common.h"
#include "cs_llm.h"
#include "cs_text.h"
#include "cs_tls.h"
#include "cs_tts.h"
#include "cs_vad.h"

#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_barge_in = 0;
static volatile sig_atomic_t g_turn_cancel = 0;

static void on_sig_stop(int sig) {
    (void)sig;
    g_stop = 1;
    g_turn_cancel = 1;
}

static void on_sig_barge_in(int sig) {
    (void)sig;
    g_barge_in = 1;
    g_turn_cancel = 1;
}

static void env_copy(char *dst, size_t cap, const char *name, const char *def) {
    const char *v = getenv(name);
    if (!v || !*v) v = def ? def : "";
    snprintf(dst, cap, "%s", v);
}

static void env_copy_trim(char *dst, size_t cap, const char *name, const char *def) {
    const char *v = getenv(name);
    if (v) {
        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
    }
    if (!v || !*v) v = def ? def : "";
    size_t len = strlen(v);
    while (len > 0 && (v[len - 1] == ' ' || v[len - 1] == '\t' || v[len - 1] == '\r' || v[len - 1] == '\n')) {
        len--;
    }
    if (len == 0 && def && *def) {
        v = def;
        len = strlen(v);
    }
    if (cap == 0) return;
    if (len >= cap) len = cap - 1;
    memcpy(dst, v, len);
    dst[len] = '\0';
}

static int env_int(const char *name, int def, int lo, int hi) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (!end || *end) return def;
    if (x < lo) x = lo;
    if (x > hi) x = hi;
    return (int)x;
}

static double env_double(const char *name, double def, double lo, double hi) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end = NULL;
    double x = strtod(v, &end);
    if (!end || *end) return def;
    if (x < lo) x = lo;
    if (x > hi) x = hi;
    return x;
}

static void load_config(cs_config *c) {
    memset(c, 0, sizeof(*c));
    env_copy_trim(c->asr_provider, sizeof(c->asr_provider), "CS_ASR_PROVIDER", "volc_sauc");
    env_copy_trim(c->asr_url, sizeof(c->asr_url), "CS_ASR_URL",
                  strcmp(c->asr_provider, "openai_http") == 0
                      ? "https://api.siliconflow.cn/v1"
                      : "wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async");
    env_copy_trim(c->asr_api_key, sizeof(c->asr_api_key), "CS_ASR_API_KEY", "");
    env_copy_trim(c->asr_model, sizeof(c->asr_model), "CS_ASR_MODEL",
                  strcmp(c->asr_provider, "openai_http") == 0
                      ? "FunAudioLLM/SenseVoiceSmall"
                      : "volc.seedasr.sauc.duration");

    env_copy_trim(c->llm_base_url, sizeof(c->llm_base_url), "CS_LLM_BASE_URL",
                  "https://ark.cn-beijing.volces.com/api/v3");
    env_copy_trim(c->llm_api_key, sizeof(c->llm_api_key), "CS_LLM_API_KEY", "");
    env_copy_trim(c->llm_model, sizeof(c->llm_model), "CS_LLM_MODEL", "doubao-seed-2-0-lite-260215");
    env_copy(c->llm_extra_body, sizeof(c->llm_extra_body), "CS_LLM_EXTRA_BODY",
             "{\"thinking\":{\"type\":\"disabled\"}}");
    env_copy(c->system_prompt, sizeof(c->system_prompt), "CS_SYSTEM_PROMPT", "");
    c->llm_timeout_ms = env_int("CS_LLM_TIMEOUT_MS", 20000, 3000, 60000);
    c->max_history_turns = env_int("CS_MAX_HISTORY_TURNS", 6, 0, 6);
    c->max_history_chars = env_int("CS_MAX_HISTORY_CHARS", 2000, 200, 8000);
    c->history_ttl_sec = env_int("CS_HISTORY_TTL_SEC", 300, 30, 3600);

    env_copy_trim(c->tts_provider, sizeof(c->tts_provider), "CS_TTS_PROVIDER", "volc_bidi");
    env_copy_trim(c->tts_url, sizeof(c->tts_url), "CS_TTS_URL",
                  strcmp(c->tts_provider, "openai_http") == 0
                      ? "https://api.siliconflow.cn/v1"
                      : "wss://openspeech.bytedance.com/api/v3/tts/bidirection");
    env_copy_trim(c->tts_api_key, sizeof(c->tts_api_key), "CS_TTS_API_KEY", "");
    env_copy_trim(c->tts_model, sizeof(c->tts_model), "CS_TTS_MODEL",
                  strcmp(c->tts_provider, "openai_http") == 0
                      ? "FunAudioLLM/CosyVoice2-0.5B"
                      : "seed-tts-2.0");
    env_copy_trim(c->tts_voice, sizeof(c->tts_voice), "CS_TTS_VOICE", "zh_female_vv_uranus_bigtts");
    env_copy_trim(c->tts_format, sizeof(c->tts_format), "CS_TTS_FORMAT",
                  strcmp(c->tts_provider, "openai_http") == 0 ? "wav" : "pcm");
    c->tts_sample_rate = env_int("CS_TTS_SAMPLE_RATE", 24000, 8000, 48000);
    c->tts_timeout_ms = env_int("CS_TTS_TIMEOUT_MS", 20000, 3000, 60000);

    env_copy(c->mic_fifo, sizeof(c->mic_fifo), "CS_MIC_FIFO", "");
    env_copy(c->apps_dir, sizeof(c->apps_dir), "CS_APPS_DIR", "/data/lx06/apps");
    env_copy(c->script_id, sizeof(c->script_id), "LX06_SCRIPT_ID", "cascade_standalone_watch.sh");
    env_copy(c->mcp_scripts, sizeof(c->mcp_scripts), "CS_MCP_SCRIPTS", "");
    env_copy(c->greeting_text, sizeof(c->greeting_text), "MODEL_GREETING", "我在呢，请说。");
    env_copy(c->alsa_device, sizeof(c->alsa_device), "CS_ALSA_DEVICE", "notify");
    env_copy(c->ca_file, sizeof(c->ca_file), "CS_CA_FILE", "");
    c->input_gain_db = env_double("CS_INPUT_GAIN_DB", 0.0, -12.0, 12.0);
    c->idle_seconds = env_int("CS_IDLE_SECONDS", 120, 0, 3600);
    c->tail_mute_ms = env_int("CS_PLAYBACK_TAIL_MUTE_MS", 300, 0, 5000);
    c->max_seconds = env_int("CS_MAX_SECONDS", 900, 30, 86400);
    c->short_silence_ms = env_int("CS_SHORT_SILENCE_MS", 450, 200, 3000);
    c->long_silence_ms = env_int("CS_LONG_SILENCE_MS", 650, 300, 4000);
    c->max_utterance_ms = env_int("CS_MAX_UTTERANCE_MS", 15000, 3000, 30000);
    c->playback_enabled = env_int("CS_PLAYBACK", 1, 0, 1);
}

#define CS_PREROLL_SAMPLES 8000u /* 500ms @ 16kHz */

static void preroll_push(int16_t *ring, size_t *head, size_t *len,
                         const int16_t *samples, size_t count) {
    if (!samples || count == 0) return;
    for (size_t i = 0; i < count; ++i) {
        ring[*head] = samples[i];
        *head = (*head + 1u) % CS_PREROLL_SAMPLES;
        if (*len < CS_PREROLL_SAMPLES) (*len)++;
    }
}

static void preroll_flush_to_asr(cs_asr *asr, const int16_t *ring, size_t head, size_t len) {
    if (len == 0) return;
    size_t start = (head + CS_PREROLL_SAMPLES - len) % CS_PREROLL_SAMPLES;
    size_t first = CS_PREROLL_SAMPLES - start;
    if (first > len) first = len;
    cs_asr_feed(asr, ring + start, first);
    if (len > first) {
        cs_asr_feed(asr, ring, len - first);
    }
}

/* Streaming bridge from LLM delta -> SentenceSplitter -> TTS -> aplay */
typedef struct {
    cs_splitter splitter;
    cs_tts *tts;
    int tts_started;
    cs_player *player;
    int spoke_any;
} respond_pipe_ctx;

static int tts_pcm_to_player(const uint8_t *pcm, size_t len, void *vctx) {
    respond_pipe_ctx *p = (respond_pipe_ctx *)vctx;
    if (g_turn_cancel || g_stop) return -1;
    if (!p->spoke_any) {
        p->spoke_any = 1;
        cs_dialog_light(CS_LIGHT_SPEAKING);
    }
    return cs_player_write_pcm(p->player, pcm, len);
}

static void splitter_clause_to_tts(const char *clause, void *vctx) {
    respond_pipe_ctx *p = (respond_pipe_ctx *)vctx;
    if (g_turn_cancel || g_stop || !clause || !*clause) return;
    if (!p->tts_started) {
        if (cs_tts_begin(p->tts, &g_turn_cancel, tts_pcm_to_player, p) == 0) {
            p->tts_started = 1;
        }
    }
    if (p->tts_started) {
        (void)cs_tts_feed(p->tts, clause);
    }
}

static void llm_delta_to_splitter(const char *delta, void *vctx) {
    respond_pipe_ctx *p = (respond_pipe_ctx *)vctx;
    if (g_turn_cancel || g_stop) return;
    cs_splitter_feed(&p->splitter, delta, splitter_clause_to_tts, p);
}

static int run_check_mode(const cs_config *cfg) {
    char err[256] = "";
    int lrc = cs_llm_check(cfg, err, sizeof(err));
    if (lrc != 0) {
        fprintf(stderr, "%s\n", err);
        return lrc;
    }
    if (cs_asr_check(cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 5;
    }
    if (cs_tts_check(cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 6;
    }
    cs_log("check ok (asr=%s llm=%s tts=%s)", cfg->asr_provider, cfg->llm_model, cfg->tts_provider);
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig_stop;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_sig_barge_in;
    sigaction(SIGUSR1, &sa, NULL);

    cs_config cfg;
    load_config(&cfg);

    /* Initialize TLS/zlib once at startup if any endpoint uses TLS */
    if (strncmp(cfg.asr_url, "wss://", 6) == 0 || strncmp(cfg.asr_url, "https://", 8) == 0 ||
        strncmp(cfg.llm_base_url, "https://", 8) == 0 ||
        strncmp(cfg.tts_url, "wss://", 6) == 0 || strncmp(cfg.tts_url, "https://", 8) == 0) {
        (void)cs_tls_global_init(cfg.ca_file[0] ? cfg.ca_file : NULL);
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--check") == 0) {
            int rc = run_check_mode(&cfg);
            cs_tls_global_cleanup();
            return rc;
        }
    }

    if (!cfg.llm_api_key[0] || !cfg.llm_base_url[0]) {
        cs_dialog_log("错误", "缺少大模型 API Key 或接口地址，请到脚本扩展中完成配置");
        cs_tls_global_cleanup();
        return 3;
    }

    cs_dialog_light(CS_LIGHT_WAKE);
    cs_mphelper_pause();

    cs_mcp_registry mcp;
    cs_mcp_discover(&mcp, &cfg);
    cs_dialog_logf("成功", "独立流式级联已就绪，可以开始说话（已加载 %d 个本机 MCP）", mcp.count);

    cs_player player;
    cs_player_init(&player, &cfg);

    cs_mic mic;
    if (cs_mic_open(&mic, &cfg, 5000, &g_stop) != 0) {
        cs_dialog_log("错误", "无法打开麦克风通道，已退出对话");
        cs_dialog_light(CS_LIGHT_END);
        cs_player_destroy(&player);
        cs_tls_global_cleanup();
        return 21;
    }

    cs_asr asr;
    cs_asr_init(&asr, &cfg);
    cs_tts tts;
    cs_tts_init(&tts, &cfg);
    cs_llm llm;
    cs_llm_init(&llm, &cfg, &mcp);
    cs_vad vad;
    cs_vad_init(&vad, cfg.short_silence_ms, cfg.long_silence_ms, cfg.max_utterance_ms);

    int64_t session_deadline = cs_now_ms() + (int64_t)cfg.max_seconds * 1000LL;
    int64_t idle_ms = (cfg.idle_seconds > 0) ? (int64_t)cfg.idle_seconds * 1000LL : 0;
    int16_t pcm_buf[1600]; /* up to 100ms @ 16kHz */
    int16_t preroll[CS_PREROLL_SAMPLES];

    /* Play local cached greeting first (if available), then drain stale FIFO audio during tail mute */
    if (cfg.greeting_text[0] && !g_stop) {
        if (cs_play_local_greeting(&cfg, &g_stop)) {
            int64_t mute_end = cs_now_ms() + (int64_t)cfg.tail_mute_ms;
            while (cs_now_ms() < mute_end && !g_stop) {
                int n = cs_mic_read(&mic, pcm_buf, 1600, 30, &g_stop);
                if (n < 0) { g_stop = 1; break; }
            }
        }
    }

    int turn_no = 0;
    int64_t last_activity_ms = cs_now_ms();
    int refresh_after_mute = 0;

    while (!g_stop && cs_now_ms() < session_deadline) {
        g_barge_in = 0;
        g_turn_cancel = 0;
        turn_no++;

        /* Drain any stale buffered FIFO audio during tail mute before listening */
        while (cs_player_is_muted(&player) && !g_stop) {
            int n = cs_mic_read(&mic, pcm_buf, 1600, 30, &g_stop);
            if (n < 0) { g_stop = 1; break; }
        }
        if (g_stop) break;
        if (refresh_after_mute) {
            last_activity_ms = cs_now_ms();
            refresh_after_mute = 0;
        }
        if (cs_now_ms() >= session_deadline) {
            cs_dialog_log("信息", "达到最长会话时间，自动退出流式级联对话");
            break;
        }
        if (idle_ms > 0 && (cs_now_ms() - last_activity_ms) >= idle_ms) {
            cs_dialog_log("信息", "长时间未说话，自动退出流式级联对话");
            break;
        }

        cs_dialog_light(CS_LIGHT_LISTENING);
        cs_vad_reset(&vad);
        size_t preroll_head = 0, preroll_len = 0;
        int got_speech = 0;
        int asr_started = 0;
        int asr_begin_failed = 0;
        int mic_eof = 0;
        int idle_expired = 0;
        int session_expired = 0;

        while (!g_stop && !g_turn_cancel) {
            int n = cs_mic_read(&mic, pcm_buf, 1600, 50, &g_turn_cancel);
            if (n < 0) {
                mic_eof = 1;
                break;
            }
            if (n == 0) {
                int64_t now = cs_now_ms();
                if (now >= session_deadline) {
                    session_expired = 1;
                    break;
                }
                if (!got_speech && idle_ms > 0 && (now - last_activity_ms) >= idle_ms) {
                    idle_expired = 1;
                    break;
                }
                continue;
            }

            if (!got_speech) {
                preroll_push(preroll, &preroll_head, &preroll_len, pcm_buf, (size_t)n);
                cs_vad_event vev = cs_vad_feed(&vad, pcm_buf, (size_t)n, 1);
                if (vev == CS_VAD_SPEECH_START) {
                    if (cs_asr_begin(&asr, &g_turn_cancel) != 0) {
                        cs_dialog_log("错误", "语音识别会话启动失败，已退出对话");
                        asr_begin_failed = 1;
                        break;
                    }
                    asr_started = 1;
                    got_speech = 1;
                    preroll_flush_to_asr(&asr, preroll, preroll_head, preroll_len);
                    preroll_head = 0;
                    preroll_len = 0;
                } else {
                    int64_t now = cs_now_ms();
                    if (now >= session_deadline) {
                        session_expired = 1;
                        break;
                    }
                    if (idle_ms > 0 && (now - last_activity_ms) >= idle_ms) {
                        idle_expired = 1;
                        break;
                    }
                }
            } else {
                cs_asr_feed(&asr, pcm_buf, (size_t)n);
                int use_short = (vad.speech_ms < 2500);
                cs_vad_event vev = cs_vad_feed(&vad, pcm_buf, (size_t)n, use_short);
                if (vev == CS_VAD_ENDPOINT_SILENCE || vev == CS_VAD_MAX_DURATION) {
                    break;
                }
                if (cs_asr_has_definite(&asr)) {
                    break;
                }
                if (cs_now_ms() >= session_deadline) {
                    session_expired = 1;
                    break;
                }
            }
        }

        if (asr_begin_failed || g_stop || mic_eof) {
            if (asr_started) cs_asr_abort(&asr);
            break;
        }
        if (g_barge_in) {
            if (asr_started) cs_asr_abort(&asr);
            cs_player_interrupt(&player);
            cs_dialog_light(CS_LIGHT_INTERRUPTED);
            cs_dialog_log("警告", "检测到打断，已停止当前播报");
            last_activity_ms = cs_now_ms();
            continue;
        }
        if (session_expired) {
            if (asr_started) cs_asr_abort(&asr);
            cs_dialog_log("信息", "达到最长会话时间，自动退出流式级联对话");
            break;
        }
        if (!got_speech || idle_expired) {
            if (asr_started) cs_asr_abort(&asr);
            cs_dialog_log("信息", "长时间未说话，自动退出流式级联对话");
            break;
        }

        cs_dialog_light(CS_LIGHT_THINKING);
        cs_asr_result ares;
        if (cs_asr_finish(&asr, 6000, &ares) != 0) {
            if (ares.cancelled && g_barge_in) {
                cs_player_interrupt(&player);
                last_activity_ms = cs_now_ms();
                continue;
            }
            cs_dialog_logf("错误", "语音识别失败：%s", ares.err);
            cs_say_local_notice("语音识别开小差了，请再说一次。");
            last_activity_ms = cs_now_ms();
            continue;
        }

        if (ares.text[0]) {
            cs_dialog_log("我说", ares.text);
        }
        cs_intent_kind intent = cs_classify_local_intent(ares.text);
        if (intent == CS_INTENT_NOISE) {
            /* Do not refresh last_activity_ms on noise/filler so idle timeout remains accurate. */
            cs_log("turn=%d ignored noise/filler", turn_no);
            continue;
        }
        if (intent == CS_INTENT_EXIT) {
            cs_dialog_log("信息", "收到结束词，退出流式级联对话");
            break;
        }
        if (intent == CS_INTENT_VOLUME_UP || intent == CS_INTENT_VOLUME_DOWN) {
            cs_buf vres;
            cs_buf_init(&vres);
            int ed = 0;
            const char *vargs = (intent == CS_INTENT_VOLUME_UP)
                ? "{\"operation\":\"adjust\",\"direction\":\"up\"}"
                : "{\"operation\":\"adjust\",\"direction\":\"down\"}";
            cs_dialog_log("工具", intent == CS_INTENT_VOLUME_UP ? "本机音量控制：调大" : "本机音量控制：调小");
            (void)cs_mcp_execute(&mcp, &cfg, "volume_control", vargs, &vres, &ed);
            cs_buf_free(&vres);
            last_activity_ms = cs_now_ms();
            continue;
        }

        last_activity_ms = cs_now_ms();

        /* Stream LLM SSE -> SentenceSplitter -> TTS -> aplay */
        respond_pipe_ctx pctx;
        memset(&pctx, 0, sizeof(pctx));
        cs_splitter_init(&pctx.splitter);
        pctx.tts = &tts;
        pctx.player = &player;

        cs_llm_result lres;
        int lrc = cs_llm_stream_reply(&llm, ares.text, &g_turn_cancel,
                                      llm_delta_to_splitter, &pctx, &lres);
        if (lrc == 0 && !g_turn_cancel && !g_stop) {
            cs_splitter_flush(&pctx.splitter, splitter_clause_to_tts, &pctx);
        }
        cs_splitter_free(&pctx.splitter);

        if (lrc != 0 && !lres.cancelled && !g_stop) {
            cs_dialog_logf("错误", "大模型响应失败：%s", lres.err);
            cs_say_local_notice("网络开小差了，请稍后再试。");
        } else if (lres.ok && lres.full_reply.data && lres.full_reply.data[0]) {
            cs_dialog_log("回复", lres.full_reply.data);
        }

        if (pctx.tts_started) {
            if (g_turn_cancel || g_stop) {
                cs_tts_abort(&tts);
                cs_player_interrupt(&player);
            } else {
                char terr[256] = "";
                if (cs_tts_finish(&tts, cfg.tts_timeout_ms, terr, sizeof(terr)) != 0) {
                    cs_dialog_logf("警告", "语音合成异常：%s", terr);
                }
                cs_player_drain(&player, &g_turn_cancel);
            }
        }

        int should_end = lres.end_dialog;
        cs_buf_free(&lres.full_reply);

        if (g_barge_in) {
            cs_player_interrupt(&player);
            cs_dialog_light(CS_LIGHT_INTERRUPTED);
            cs_dialog_log("警告", "检测到打断，已停止当前播报");
            last_activity_ms = cs_now_ms();
            continue;
        }
        if (should_end) {
            cs_dialog_log("信息", "MCP 操作播报完成，结束本次对话");
            break;
        }
        last_activity_ms = cs_now_ms();
        refresh_after_mute = 1;
    }

    cs_asr_destroy(&asr);
    cs_tts_destroy(&tts);
    cs_llm_destroy(&llm);
    cs_player_destroy(&player);
    cs_mic_close(&mic);
    cs_dialog_light(CS_LIGHT_END);
    cs_tls_global_cleanup();
    return 0;
}
