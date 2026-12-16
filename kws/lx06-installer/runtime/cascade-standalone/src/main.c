/* LX06 Pure C11 Standalone Full-Duplex Streaming Cascade Client
 * (20ms Duplex Audio Pump + Echo Reference + Control ASR + ASR + LLM + TTS + Local MCP)
 * Zero external link-time TLS/zlib/opus dependencies (dlopen libssl/libcrypto/libz/libopus).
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
#include "cs_turn.h"
#include "cs_vad.h"

#include "../../common/control_asr.h"
#include "../../doubao/src/echo.h"
#include "../../doubao/src/text_match.h"

#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_barge_in = 0;
static volatile sig_atomic_t g_asr_cancel = 0;

static void on_sig_stop(int sig) {
    (void)sig;
    g_stop = 1;
    g_asr_cancel = 1;
}

static void on_sig_barge_in(int sig) {
    (void)sig;
    g_barge_in = 1;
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
    env_copy(c->goodbye_words, sizeof(c->goodbye_words), "CS_GOODBYE", "再见,拜拜,退下,结束对话");
    env_copy(c->interrupt_words, sizeof(c->interrupt_words), "CS_INTERRUPT",
             "等一下,等等,停一下,你说的不对,你说得不对");
    env_copy_trim(c->listen_end_word, sizeof(c->listen_end_word), "CS_LISTEN_END_WORD", "请回答");
    env_copy(c->alsa_device, sizeof(c->alsa_device), "CS_ALSA_DEVICE", "notify");
    env_copy(c->ca_file, sizeof(c->ca_file), "CS_CA_FILE", "");
    c->input_gain_db = env_double("CS_INPUT_GAIN_DB", 0.0, -12.0, 12.0);
    c->barge_any = env_int("CS_BARGE_ANY", 0, 0, 1);
    c->barge_rms = env_int("CS_BARGE_RMS", (int)DB_BARGE_DEFAULT_RMS,
                           (int)DB_BARGE_MIN_RMS, (int)DB_BARGE_MAX_RMS);
    c->echo_protection = env_int("CS_ECHO_PROTECTION", 0, 0, 1);
    c->listen_pause_ms = env_int("CS_LISTEN_PAUSE_MS", 0, 0, 8000);
    c->trace_asr = env_int("CS_TRACE_ASR", 0, 0, 1);
    c->idle_seconds = env_int("CS_IDLE_SECONDS", 120, 0, 3600);
    c->tail_mute_ms = env_int("CS_PLAYBACK_TAIL_MUTE_MS", 500, 0, 5000);
    c->max_seconds = env_int("CS_MAX_SECONDS", 900, 30, 86400);
    c->short_silence_ms = env_int("CS_SHORT_SILENCE_MS", 650, 200, 3000);
    c->long_silence_ms = env_int("CS_LONG_SILENCE_MS", 850, 300, 4000);
    c->max_utterance_ms = env_int("CS_MAX_UTTERANCE_MS", 15000, 3000, 30000);
    c->playback_enabled = env_int("CS_PLAYBACK", 1, 0, 1);
}

#define CS_FRAME_SAMPLES 320u   /* 20ms @ 16kHz = 640 bytes (DB_ECHO_FRAME_BYTES) */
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

static void on_player_pcm_ref(const uint8_t *pcm, size_t len, unsigned sample_rate, void *ctx) {
    db_echo *echo = (db_echo *)ctx;
    if (!echo || !pcm || len == 0) return;
    db_echo_reference_rate(echo, pcm, len, (uint64_t)cs_now_ms(), sample_rate);
}

/* Strip trailing listen_end_word (e.g. "请回答") and trailing punctuation when CS_LISTEN_PAUSE_MS > 0 */
static void strip_listen_end_word(char *text, const char *end_word) {
    if (!text || !*text || !end_word || !*end_word) return;
    char *last = NULL;
    for (char *p = strstr(text, end_word); p; p = strstr(p + 1, end_word)) {
        last = p;
    }
    if (!last) return;
    /* Only strip if end_word sits at the tail (ignoring trailing punctuation/spaces) */
    const char *tail = last + strlen(end_word);
    while (*tail) {
        unsigned char c = (unsigned char)*tail;
        if (c == ' ' || c == '\t' || c == '.' || c == '!' || c == '?' || c == ',' || c == ';') {
            tail++;
            continue;
        }
        if ((unsigned char)tail[0] == 0xE3 && (unsigned char)tail[1] == 0x80 && (unsigned char)tail[2] == 0x82) {
            tail += 3; /* 。 */
            continue;
        }
        if ((unsigned char)tail[0] == 0xEF && (unsigned char)tail[1] == 0xBC &&
            ((unsigned char)tail[2] == 0x8C || (unsigned char)tail[2] == 0x81 || (unsigned char)tail[2] == 0x9F)) {
            tail += 3; /* ，！？ */
            continue;
        }
        return; /* Extra speech after end_word; do not strip */
    }
    *last = '\0';
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t')) {
        text[--len] = '\0';
    }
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
    cs_dialog_logf("成功", "独立流式级联已就绪，可以开始说话（已加载 %d 个本机 MCP，%s）",
                   mcp.count, cfg.barge_any ? "人声打断" : "打断词");

    db_echo echo;
    memset(&echo, 0, sizeof(echo));
    pthread_mutex_init(&echo.lock, NULL);
    echo.speech_rms = (unsigned)cfg.barge_rms;
    echo.strong_protection = (unsigned)cfg.echo_protection;
    echo.require_reference = 1;

    cs_player player;
    cs_player_init(&player, &cfg);
    cs_player_set_ref_cb(&player, on_player_pcm_ref, &echo);

    cs_mic mic;
    if (cs_mic_open(&mic, &cfg, 5000, &g_stop) != 0) {
        cs_dialog_log("错误", "无法打开麦克风通道，已退出对话");
        cs_dialog_light(CS_LIGHT_END);
        cs_player_destroy(&player);
        pthread_mutex_destroy(&echo.lock);
        cs_tls_global_cleanup();
        return 21;
    }

    lx06_control_asr *local_guard = NULL;
    if (!cfg.barge_any) {
        const char *sock = getenv("LX06_CONTROL_ASR_SOCKET");
        local_guard = lx06_control_asr_open(sock ? sock : "");
        if (!local_guard) {
            cs_log("control_asr socket unavailable; keyword barge-in inactive");
        }
    }

    cs_asr asr;
    cs_asr_init(&asr, &cfg);
    cs_tts tts;
    cs_tts_init(&tts, &cfg);
    cs_llm llm;
    cs_llm_init(&llm, &cfg, &mcp);
    cs_vad vad;
    int vad_short = cfg.listen_pause_ms > 0 ? cfg.listen_pause_ms : cfg.short_silence_ms;
    int vad_long = cfg.listen_pause_ms > 0 ? cfg.listen_pause_ms : cfg.long_silence_ms;
    cs_vad_init(&vad, vad_short, vad_long, cfg.max_utterance_ms);
    cs_turn turn;
    cs_turn_init(&turn, &cfg, &llm, &tts, &player, &g_stop);

    int64_t session_deadline = cs_now_ms() + (int64_t)cfg.max_seconds * 1000LL;
    int64_t idle_ms = (cfg.idle_seconds > 0) ? (int64_t)cfg.idle_seconds * 1000LL : 0;

    /* Play local cached greeting first, then drain stale FIFO audio during tail mute */
    int16_t drain_buf[1600];
    if (cfg.greeting_text[0] && !g_stop) {
        if (cs_play_local_greeting(&cfg, &g_stop)) {
            int64_t mute_end = cs_now_ms() + (int64_t)cfg.tail_mute_ms;
            while (cs_now_ms() < mute_end && !g_stop) {
                int n = cs_mic_read(&mic, drain_buf, 1600, 30, &g_stop);
                if (n < 0) { g_stop = 1; break; }
            }
        }
    }

    int16_t frame_acc[CS_FRAME_SAMPLES];
    size_t frame_fill = 0;
    int16_t preroll[CS_PREROLL_SAMPLES];
    size_t preroll_head = 0, preroll_len = 0;

    int got_speech = 0;
    int asr_started = 0;
    int listening_light_set = 0;
    int guard_protecting = 0;
    int refresh_after_mute = 0;
    int turn_no = 0;
    uint64_t reply_serial = 0;
    int64_t last_activity_ms = cs_now_ms();
    char last_spoken[2048] = "";
    int64_t last_spoken_ms = 0;

    /* ---- 20ms Full-Duplex Main Event Pump ---- */
    while (!g_stop) {
        int64_t now = cs_now_ms();
        if (now >= session_deadline) {
            cs_dialog_log("信息", "达到最长会话时间，自动退出流式级联对话");
            break;
        }

        /* 1. Poll async Turn completion */
        int turn_end_dialog = 0;
        if (cs_turn_poll_done(&turn, &turn_end_dialog)) {
            cs_turn_get_spoken(&turn, last_spoken, sizeof(last_spoken), &last_spoken_ms);
            if (turn_end_dialog) {
                cs_dialog_log("信息", "MCP 操作播报完成，结束本次对话");
                break;
            }
            refresh_after_mute = 1;
            last_activity_ms = cs_now_ms();
            listening_light_set = 0;
        }

        int turn_busy = cs_turn_is_active(&turn);
        int playing = cs_player_is_playing(&player);
        int muted = cs_player_is_muted(&player);

        /* 2. Handle external SIGUSR1 barge-in */
        if (g_barge_in) {
            g_barge_in = 0;
            if (asr_started) { cs_asr_abort(&asr); asr_started = 0; }
            got_speech = 0;
            cs_vad_reset(&vad);
            preroll_head = preroll_len = 0;
            if (turn_busy || playing) {
                cs_turn_cancel(&turn);
                cs_turn_wait(&turn);
                cs_turn_get_spoken(&turn, last_spoken, sizeof(last_spoken), &last_spoken_ms);
                cs_dialog_light(CS_LIGHT_INTERRUPTED);
                cs_dialog_log("警告", "检测到打断，已停止当前播报");
            }
            last_activity_ms = cs_now_ms();
            listening_light_set = 0;
            continue;
        }

        /* 3. Read one 20ms mic frame (accumulate until 320 samples = 640 bytes) */
        int n = cs_mic_read(&mic, frame_acc + frame_fill, CS_FRAME_SAMPLES - frame_fill, 30, &g_stop);
        if (n < 0) {
            /* Mic EOF: if a Turn is already running, let it finish cleanly unless stopped */
            if (cs_turn_is_active(&turn) && !g_stop) {
                cs_turn_wait(&turn);
                int ed = 0;
                pthread_mutex_lock(&turn.mu);
                ed = turn.end_dialog;
                pthread_mutex_unlock(&turn.mu);
                if (ed) {
                    cs_dialog_log("信息", "MCP 操作播报完成，结束本次对话");
                }
            }
            break;
        }
        now = cs_now_ms();
        if (n == 0) {
            if (!turn_busy && !muted && !got_speech && idle_ms > 0 && (now - last_activity_ms) >= idle_ms) {
                cs_dialog_log("信息", "长时间未说话，自动退出流式级联对话");
                break;
            }
            continue;
        }
        frame_fill += (size_t)n;
        if (frame_fill < CS_FRAME_SAMPLES) {
            continue;
        }
        frame_fill = 0;

        /* 4A. Active Turn / Playback state: run keyword or human-speech barge-in */
        if (turn_busy || playing) {
            char cur_spoken[2048];
            int64_t dummy_ts = 0;
            cs_turn_get_spoken(&turn, cur_spoken, sizeof(cur_spoken), &dummy_ts);

            if (!cfg.barge_any && local_guard) {
                uint8_t clean_pcm[DB_ECHO_FRAME_BYTES];
                (void)db_echo_keyword_filter(&echo, (const uint8_t *)frame_acc, (uint64_t)now, clean_pcm);
                lx06_control_asr_reply(local_guard, reply_serial);
                if (lx06_control_asr_feed(local_guard, 1, clean_pcm, DB_ECHO_FRAME_BYTES, (uint64_t)now) == 0) {
                    guard_protecting = 1;
                    uint64_t preply = 0;
                    const char *partial = lx06_control_asr_partial(local_guard, &preply);
                    if (partial && *partial && preply == reply_serial &&
                        xz_text_matches_list_exact(partial, cfg.interrupt_words) &&
                        !xz_self_echo(partial, cur_spoken, "", cfg.goodbye_words, cfg.interrupt_words)) {
                        (void)lx06_control_asr_end_utterance(local_guard, reply_serial, (uint64_t)now);
                    }
                    char ctrl_txt[1024];
                    int got = lx06_control_asr_poll(local_guard, ctrl_txt, sizeof(ctrl_txt), (uint64_t)now);
                    if (got > 0 && ctrl_txt[0]) {
                        if (cfg.trace_asr) cs_dialog_logf("信息", "控制词识别：%s", ctrl_txt);
                        if (xz_self_echo(ctrl_txt, cur_spoken, "", cfg.goodbye_words, cfg.interrupt_words)) {
                            cs_log("control self-echo ignored: %s", ctrl_txt);
                        } else if (xz_text_matches_list(ctrl_txt, cfg.goodbye_words) ||
                                   strstr(ctrl_txt, "结束对话") != NULL) {
                            cs_turn_cancel(&turn);
                            cs_turn_wait(&turn);
                            cs_dialog_log("信息", "收到结束词，退出流式级联对话");
                            break;
                        } else if (xz_text_matches_list_exact(ctrl_txt, cfg.interrupt_words)) {
                            cs_turn_cancel(&turn);
                            cs_turn_wait(&turn);
                            cs_turn_get_spoken(&turn, last_spoken, sizeof(last_spoken), &last_spoken_ms);
                            cs_dialog_light(CS_LIGHT_INTERRUPTED);
                            cs_dialog_log("警告", "检测到打断词，已停止当前播报");
                            (void)lx06_control_asr_feed(local_guard, 0, NULL, 0, (uint64_t)now);
                            guard_protecting = 0;
                            cs_vad_reset(&vad);
                            preroll_head = preroll_len = 0;
                            got_speech = 0;
                            last_activity_ms = cs_now_ms();
                            listening_light_set = 0;
                        }
                    }
                }
            } else if (cfg.barge_any && playing) {
                uint8_t clean_pcm[DB_ECHO_FRAME_BYTES];
                int speech_hit = db_echo_filter(&echo, (const uint8_t *)frame_acc, 1, (uint64_t)now, clean_pcm);
                if (speech_hit) {
                    cs_turn_cancel(&turn);
                    cs_turn_wait(&turn);
                    cs_turn_get_spoken(&turn, last_spoken, sizeof(last_spoken), &last_spoken_ms);
                    cs_dialog_light(CS_LIGHT_INTERRUPTED);
                    cs_dialog_log("警告", "检测到人声打断，已停止当前播报");

                    /* Replay echo.lead[] frames + triggering frame into next ASR turn */
                    cs_vad_reset(&vad);
                    preroll_head = preroll_len = 0;
                    pthread_mutex_lock(&echo.lock);
                    unsigned lcnt = echo.lead_count;
                    if (lcnt > DB_ECHO_LEAD_FRAMES) lcnt = DB_ECHO_LEAD_FRAMES;
                    unsigned lstart = (echo.lead_index + DB_ECHO_LEAD_FRAMES - lcnt) % DB_ECHO_LEAD_FRAMES;
                    for (unsigned k = 0; k < lcnt; ++k) {
                        const int16_t *lf = (const int16_t *)echo.lead[(lstart + k) % DB_ECHO_LEAD_FRAMES];
                        preroll_push(preroll, &preroll_head, &preroll_len, lf, CS_FRAME_SAMPLES);
                    }
                    pthread_mutex_unlock(&echo.lock);
                    preroll_push(preroll, &preroll_head, &preroll_len, (const int16_t *)clean_pcm, CS_FRAME_SAMPLES);

                    g_asr_cancel = 0;
                    if (cs_asr_begin(&asr, &g_asr_cancel) == 0) {
                        asr_started = 1;
                        got_speech = 1;
                        vad.speech_started = 1;
                        vad.in_speech = 1;
                        vad.utterance_ms = (int)(preroll_len * 1000u / 16000u);
                        preroll_flush_to_asr(&asr, preroll, preroll_head, preroll_len);
                        preroll_head = preroll_len = 0;
                    }
                    last_activity_ms = cs_now_ms();
                    listening_light_set = 1;
                }
            }
            continue;
        }

        /* 4B. Tail-mute drain right after playback ends */
        if (muted) {
            if (guard_protecting && local_guard) {
                (void)lx06_control_asr_feed(local_guard, 0, NULL, 0, (uint64_t)now);
                guard_protecting = 0;
            }
            continue;
        }

        /* 4C. Idle LISTENING state */
        if (guard_protecting && local_guard) {
            (void)lx06_control_asr_feed(local_guard, 0, NULL, 0, (uint64_t)now);
            guard_protecting = 0;
        }
        if (refresh_after_mute) {
            last_activity_ms = now;
            refresh_after_mute = 0;
        }
        if (!listening_light_set) {
            cs_dialog_light(CS_LIGHT_LISTENING);
            listening_light_set = 1;
        }

        int endpoint_hit = 0;
        if (!got_speech) {
            preroll_push(preroll, &preroll_head, &preroll_len, frame_acc, CS_FRAME_SAMPLES);
            cs_vad_event vev = cs_vad_feed(&vad, frame_acc, CS_FRAME_SAMPLES, 1);
            if (vev == CS_VAD_SPEECH_START) {
                g_asr_cancel = 0;
                if (cs_asr_begin(&asr, &g_asr_cancel) != 0) {
                    cs_dialog_log("错误", "语音识别会话启动失败，已退出对话");
                    break;
                }
                asr_started = 1;
                got_speech = 1;
                preroll_flush_to_asr(&asr, preroll, preroll_head, preroll_len);
                preroll_head = preroll_len = 0;
            } else if (idle_ms > 0 && (now - last_activity_ms) >= idle_ms) {
                cs_dialog_log("信息", "长时间未说话，自动退出流式级联对话");
                break;
            }
        } else {
            cs_asr_feed(&asr, frame_acc, CS_FRAME_SAMPLES);
            int use_short = (vad.speech_ms < 2500);
            cs_vad_event vev = cs_vad_feed(&vad, frame_acc, CS_FRAME_SAMPLES, use_short);
            if (vev == CS_VAD_ENDPOINT_SILENCE || vev == CS_VAD_MAX_DURATION) {
                endpoint_hit = 1;
            } else if (cfg.listen_pause_ms > 0 && cfg.listen_end_word[0]) {
                char partial_txt[2048];
                cs_asr_get_latest_text(&asr, partial_txt, sizeof(partial_txt));
                if (partial_txt[0] && xz_text_matches_phrase(partial_txt, cfg.listen_end_word)) {
                    endpoint_hit = 1;
                }
            } else if (cs_asr_has_definite(&asr) && vad.utterance_ms >= 800) {
                endpoint_hit = 1;
            }
        }

        if (!endpoint_hit) continue;

        /* 5. Utterance complete: finalize ASR -> echo check -> local intent -> dispatch async Turn */
        turn_no++;
        got_speech = 0;
        asr_started = 0;
        cs_vad_reset(&vad);
        preroll_head = preroll_len = 0;
        listening_light_set = 0;

        cs_dialog_light(CS_LIGHT_THINKING);
        cs_asr_result ares;
        if (cs_asr_finish(&asr, 6000, &ares) != 0) {
            if (ares.cancelled && g_stop) break;
            cs_dialog_logf("错误", "语音识别失败：%s", ares.err);
            cs_say_local_notice("语音识别开小差了，请再说一次。");
            last_activity_ms = cs_now_ms();
            continue;
        }

        if (cfg.listen_pause_ms > 0 && cfg.listen_end_word[0]) {
            strip_listen_end_word(ares.text, cfg.listen_end_word);
        }

        if (ares.text[0]) {
            /* Text-level self-echo filter within 5s of previous reply */
            if (last_spoken[0] && last_spoken_ms > 0 && (cs_now_ms() - last_spoken_ms) < 5000 &&
                xz_text_is_echo(ares.text, last_spoken)) {
                if (cfg.trace_asr) cs_dialog_logf("信息", "忽略自回声：%s", ares.text);
                cs_log("turn=%d ignored self-echo: %s", turn_no, ares.text);
                continue;
            }
            cs_dialog_log("我说", ares.text);
        }

        cs_intent_kind intent = cs_classify_local_intent(ares.text, cfg.goodbye_words);
        if (intent == CS_INTENT_NOISE) {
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
        reply_serial++;
        if (cs_turn_start(&turn, ares.text, reply_serial) != 0) {
            cs_dialog_log("错误", "无法启动对话响应线程");
            continue;
        }
    }

    if (asr_started) cs_asr_abort(&asr);
    cs_turn_destroy(&turn);
    if (local_guard) lx06_control_asr_close(local_guard);
    cs_asr_destroy(&asr);
    cs_tts_destroy(&tts);
    cs_llm_destroy(&llm);
    cs_player_destroy(&player);
    cs_mic_close(&mic);
    pthread_mutex_destroy(&echo.lock);
    cs_dialog_light(CS_LIGHT_END);
    cs_tls_global_cleanup();
    return 0;
}
