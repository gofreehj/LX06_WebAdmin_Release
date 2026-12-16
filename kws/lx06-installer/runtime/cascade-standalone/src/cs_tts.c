#define _GNU_SOURCE
#include "cs_tts.h"
#include "cs_text.h"

/* Volcengine Bidirectional TTS Event IDs & Message Types */
#define VOLC_HDR0 0x11u
#define VOLC_MSG_FULL_CLIENT 0x1u
#define VOLC_MSG_ERROR 0xFu
#define VOLC_FLAG_EVENT 0x4u
#define VOLC_SER_JSON 0x1u
#define VOLC_COMP_NONE 0x0u
#define VOLC_COMP_GZIP 0x1u

#define EV_START_CONN 1u
#define EV_FINISH_CONN 2u
#define EV_CONN_STARTED 50u
#define EV_CONN_FAILED 51u
#define EV_CONN_FINISHED 52u
#define EV_START_SESS 100u
#define EV_FINISH_SESS 102u
#define EV_SESS_STARTED 150u
#define EV_SESS_FINISHED 152u
#define EV_SESS_FAILED 153u
#define EV_TASK_REQ 200u
#define EV_TTS_SENTENCE_START 350u
#define EV_TTS_SENTENCE_END 351u
#define EV_TTS_RESPONSE 352u

static void append_be32(cs_buf *b, uint32_t v) {
    uint8_t d[4] = {
        (uint8_t)((v >> 24) & 0xFFu), (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu), (uint8_t)(v & 0xFFu)
    };
    cs_buf_append(b, d, 4);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int is_connect_event(uint32_t ev) {
    return ev == EV_START_CONN || ev == EV_FINISH_CONN ||
           ev == EV_CONN_STARTED || ev == EV_CONN_FAILED || ev == EV_CONN_FINISHED;
}

static int is_connect_server_event(uint32_t ev) {
    return ev == EV_CONN_STARTED || ev == EV_CONN_FAILED || ev == EV_CONN_FINISHED;
}

static void volc_build_json_frame(cs_buf *out, uint32_t ev, const char *sid, const char *json) {
    cs_buf_clear(out);
    uint8_t h[4] = {VOLC_HDR0, (uint8_t)((VOLC_MSG_FULL_CLIENT << 4) | VOLC_FLAG_EVENT),
                    (uint8_t)((VOLC_SER_JSON << 4) | VOLC_COMP_NONE), 0x00};
    cs_buf_append(out, h, 4);
    append_be32(out, ev);
    if (!is_connect_event(ev) && sid && *sid) {
        size_t slen = strlen(sid);
        append_be32(out, (uint32_t)slen);
        cs_buf_append(out, sid, slen);
    }
    size_t jlen = json ? strlen(json) : 0;
    append_be32(out, (uint32_t)jlen);
    if (jlen > 0) cs_buf_append(out, json, jlen);
}

typedef struct {
    int valid;
    uint8_t mtype;
    uint32_t error_code;
    int has_event;
    uint32_t event_id;
    const uint8_t *payload;
    size_t payload_len;
    int gzipped;
} volc_frame;

static int volc_decode_frame(const uint8_t *d, size_t len, volc_frame *f) {
    memset(f, 0, sizeof(*f));
    if (!d || len < 4) return -1;
    size_t off = (size_t)(d[0] & 0x0Fu) * 4u;
    if (off < 4 || off > len) return -1;

    f->mtype = (uint8_t)((d[1] >> 4) & 0x0Fu);
    uint8_t flags = (uint8_t)(d[1] & 0x0Fu);
    f->gzipped = ((d[2] & 0x0Fu) == VOLC_COMP_GZIP);

    if (f->mtype == VOLC_MSG_ERROR) {
        if (off + 4 > len) return -1;
        f->error_code = read_be32(d + off);
        off += 4;
    }
    uint8_t seq_bits = flags & 0x03u;
    if (seq_bits == 1u || seq_bits == 3u) {
        if (off + 4 > len) return -1;
        off += 4;
    }
    if ((flags & VOLC_FLAG_EVENT) == VOLC_FLAG_EVENT) {
        if (off + 4 > len) return -1;
        f->has_event = 1;
        f->event_id = read_be32(d + off);
        off += 4;
    }
    if (f->has_event) {
        if (is_connect_server_event(f->event_id)) {
            if (off + 4 <= len) {
                uint32_t cid_len = read_be32(d + off);
                if (len - (off + 4) >= (size_t)cid_len + 4u) {
                    off += 4u + cid_len;
                }
            }
        } else {
            if (off + 4 > len) return -1;
            uint32_t sid_len = read_be32(d + off);
            off += 4;
            if (off + sid_len > len) return -1;
            off += sid_len;
        }
    }
    if (off + 4 > len) return -1;
    uint32_t plen = read_be32(d + off);
    off += 4;
    if (off + plen > len) return -1;
    f->payload = d + off;
    f->payload_len = plen;
    f->valid = 1;
    return 0;
}

static void queue_clear_locked(cs_tts *t) {
    while (t->q_count > 0) {
        free(t->queue[t->q_head]);
        t->queue[t->q_head] = NULL;
        t->q_head = (t->q_head + 1) % CS_TTS_MAX_QUEUE;
        t->q_count--;
    }
}

static char *queue_pop_nonblock_locked(cs_tts *t) {
    if (t->q_count == 0) return NULL;
    char *s = t->queue[t->q_head];
    t->queue[t->q_head] = NULL;
    t->q_head = (t->q_head + 1) % CS_TTS_MAX_QUEUE;
    t->q_count--;
    pthread_cond_broadcast(&t->cv);
    return s;
}

/* ---- Volcengine Bidirectional TTS worker ---- */
static void *volc_tts_worker(void *arg) {
    cs_tts *t = (cs_tts *)arg;
    char conn_id[37], sid[37];
    cs_uuid_v4(conn_id);
    cs_uuid_v4(sid);

    const char *api_key = t->cfg->tts_api_key[0] ? t->cfg->tts_api_key : t->cfg->asr_api_key;

    cs_header hdrs[4];
    size_t nh = 0;
    if (!api_key[0]) {
        pthread_mutex_lock(&t->mu);
        t->failed = 1;
        snprintf(t->err, sizeof(t->err), "TTS API Key missing");
        pthread_cond_broadcast(&t->cv);
        pthread_mutex_unlock(&t->mu);
        return NULL;
    }
    hdrs[nh++] = (cs_header){"X-Api-Key", api_key};
    hdrs[nh++] = (cs_header){"X-Api-Resource-Id",
                             t->cfg->tts_model[0] ? t->cfg->tts_model : "seed-tts-2.0"};
    hdrs[nh++] = (cs_header){"X-Api-Connect-Id", conn_id};

    cs_ws ws;
    if (cs_ws_connect(&ws, t->cfg->tts_url, hdrs, nh, 5000, t->cancel) != 0) {
        pthread_mutex_lock(&t->mu);
        t->failed = 1;
        snprintf(t->err, sizeof(t->err), "TTS WS connect failed: %s", ws.err);
        pthread_cond_broadcast(&t->cv);
        pthread_mutex_unlock(&t->mu);
        return NULL;
    }

    cs_buf tx, rx, json, gunzipped;
    cs_buf_init(&tx);
    cs_buf_init(&rx);
    cs_buf_init(&json);
    cs_buf_init(&gunzipped);

    /* 1. StartConnection */
    volc_build_json_frame(&tx, EV_START_CONN, NULL, "{}");
    if (cs_ws_send_binary(&ws, tx.data, tx.len) != 0) {
        pthread_mutex_lock(&t->mu);
        t->failed = 1;
        snprintf(t->err, sizeof(t->err), "TTS StartConnection send failed");
        pthread_cond_broadcast(&t->cv);
        pthread_mutex_unlock(&t->mu);
        goto cleanup;
    }

    int conn_started = 0;
    int sess_started = 0;
    int sent_finish_sess = 0;
    int sess_finished = 0;
    int64_t handshake_deadline = cs_now_ms() + 6000;

    while (!sess_finished) {
        if ((t->cancel && *t->cancel) || t->aborted) break;

        /* Send queued text clauses once session is started */
        if (sess_started && !sent_finish_sess) {
            while (1) {
                char *clause = NULL;
                int close_now = 0;
                pthread_mutex_lock(&t->mu);
                if (t->aborted) {
                    pthread_mutex_unlock(&t->mu);
                    goto cleanup;
                }
                clause = queue_pop_nonblock_locked(t);
                if (!clause && t->input_closed) close_now = 1;
                pthread_mutex_unlock(&t->mu);

                if (clause) {
                    cs_buf_clear(&json);
                    cs_buf_puts(&json, "{\"event\":200,\"namespace\":\"BidirectionalTTS\",\"req_params\":{\"text\":");
                    cs_buf_append_json_str(&json, clause);
                    cs_buf_puts(&json, "}}");
                    free(clause);
                    volc_build_json_frame(&tx, EV_TASK_REQ, sid, json.data ? json.data : "{}");
                    if (cs_ws_send_binary(&ws, tx.data, tx.len) != 0) {
                        pthread_mutex_lock(&t->mu);
                        t->failed = 1;
                        snprintf(t->err, sizeof(t->err), "TTS TaskRequest send failed");
                        pthread_mutex_unlock(&t->mu);
                        goto cleanup;
                    }
                } else if (close_now) {
                    volc_build_json_frame(&tx, EV_FINISH_SESS, sid, "{}");
                    (void)cs_ws_send_binary(&ws, tx.data, tx.len);
                    sent_finish_sess = 1;
                    break;
                } else {
                    break;
                }
            }
        } else if (!sess_started && cs_now_ms() > handshake_deadline) {
            pthread_mutex_lock(&t->mu);
            t->failed = 1;
            snprintf(t->err, sizeof(t->err), "TTS session handshake timeout");
            pthread_mutex_unlock(&t->mu);
            break;
        }

        int rc = cs_ws_recv(&ws, &rx, 30, t->cancel);
        if (rc == CS_WS_TIMEOUT) continue;
        if (rc == CS_WS_CLOSED) break;
        if (rc < 0) {
            if (!(t->cancel && *t->cancel) && !t->aborted) {
                pthread_mutex_lock(&t->mu);
                t->failed = 1;
                snprintf(t->err, sizeof(t->err), "TTS ws recv error%s%s",
                         ws.err[0] ? ": " : "", ws.err);
                pthread_mutex_unlock(&t->mu);
            }
            break;
        }
        if (rc != CS_WS_BINARY) continue;

        volc_frame f;
        if (volc_decode_frame((const uint8_t *)rx.data, rx.len, &f) != 0) continue;

        if (f.mtype == VOLC_MSG_ERROR) {
            pthread_mutex_lock(&t->mu);
            t->failed = 1;
            snprintf(t->err, sizeof(t->err), "TTS error %u", f.error_code);
            pthread_mutex_unlock(&t->mu);
            break;
        }
        if (!f.has_event) continue;

        if (f.event_id == EV_CONN_STARTED && !conn_started) {
            conn_started = 1;
            cs_buf_clear(&json);
            cs_buf_puts(&json,
                        "{\"user\":{\"uid\":\"lx06_cascade_standalone\"},"
                        "\"event\":100,\"namespace\":\"BidirectionalTTS\","
                        "\"req_params\":{\"speaker\":");
            cs_buf_append_json_str(&json, t->cfg->tts_voice);
            cs_buf_printf(&json, ",\"audio_params\":{\"format\":\"pcm\",\"sample_rate\":%d}}}",
                          t->cfg->tts_sample_rate > 0 ? t->cfg->tts_sample_rate : 24000);
            volc_build_json_frame(&tx, EV_START_SESS, sid, json.data ? json.data : "{}");
            if (cs_ws_send_binary(&ws, tx.data, tx.len) != 0) {
                pthread_mutex_lock(&t->mu);
                t->failed = 1;
                snprintf(t->err, sizeof(t->err), "TTS StartSession send failed");
                pthread_mutex_unlock(&t->mu);
                break;
            }
        } else if (f.event_id == EV_SESS_STARTED) {
            sess_started = 1;
        } else if (f.event_id == EV_TTS_RESPONSE) {
            const uint8_t *pcm = f.payload;
            size_t plen = f.payload_len;
            if (f.gzipped && plen > 0) {
                if (cs_gunzip(f.payload, plen, &gunzipped) == 0 && gunzipped.data) {
                    pcm = (const uint8_t *)gunzipped.data;
                    plen = gunzipped.len;
                } else {
                    plen = 0;
                }
            }
            if (plen > 0) {
                pthread_mutex_lock(&t->mu);
                t->total_pcm_bytes += plen;
                pthread_mutex_unlock(&t->mu);
                if (t->on_pcm && t->on_pcm(pcm, plen, t->on_pcm_ctx) != 0) {
                    break;
                }
            }
        } else if (f.event_id == EV_SESS_FINISHED || f.event_id == EV_CONN_FINISHED) {
            sess_finished = 1;
        } else if (f.event_id == EV_CONN_FAILED || f.event_id == EV_SESS_FAILED) {
            pthread_mutex_lock(&t->mu);
            t->failed = 1;
            snprintf(t->err, sizeof(t->err), "TTS failed event=%u", f.event_id);
            pthread_mutex_unlock(&t->mu);
            break;
        }
    }

    if (ws.connected && !(t->cancel && *t->cancel) && !t->aborted) {
        volc_build_json_frame(&tx, EV_FINISH_CONN, NULL, "{}");
        (void)cs_ws_send_binary(&ws, tx.data, tx.len);
    }

cleanup:
    cs_ws_close(&ws);
    cs_buf_free(&tx);
    cs_buf_free(&rx);
    cs_buf_free(&json);
    cs_buf_free(&gunzipped);
    pthread_mutex_lock(&t->mu);
    t->active = 0;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    return NULL;
}

/* ---- OpenAI HTTP streaming TTS worker ---- */
typedef struct {
    cs_tts *tts;
    int is_wav;
    cs_wav_stripper stripper;
    cs_resampler resampler;
    int resampler_inited;
    cs_buf raw_pcm;
    cs_buf pcm_24k;
} openai_tts_stream_ctx;

static int openai_tts_chunk_cb(const uint8_t *data, size_t len, void *vctx) {
    openai_tts_stream_ctx *s = (openai_tts_stream_ctx *)vctx;
    if ((s->tts->cancel && *s->tts->cancel) || s->tts->aborted) return -1;
    cs_buf_clear(&s->raw_pcm);
    cs_buf_clear(&s->pcm_24k);

    if (s->is_wav) {
        if (cs_wav_stripper_feed(&s->stripper, data, len, &s->raw_pcm) != 0) {
            pthread_mutex_lock(&s->tts->mu);
            s->tts->failed = 1;
            snprintf(s->tts->err, sizeof(s->tts->err), "unsupported WAV from HTTP TTS");
            pthread_mutex_unlock(&s->tts->mu);
            return -1;
        }
        if (!s->stripper.header_parsed) return 0;
        if (!s->resampler_inited) {
            cs_resampler_reset(&s->resampler, s->stripper.sample_rate, s->stripper.channels);
            s->resampler_inited = 1;
        }
    } else {
        cs_buf_append(&s->raw_pcm, data, len);
    }

    if (s->raw_pcm.len == 0) return 0;
    cs_resampler_process(&s->resampler, (const uint8_t *)s->raw_pcm.data, s->raw_pcm.len, &s->pcm_24k);
    if (s->pcm_24k.len == 0) return 0;

    pthread_mutex_lock(&s->tts->mu);
    s->tts->total_pcm_bytes += s->pcm_24k.len;
    pthread_mutex_unlock(&s->tts->mu);
    if (s->tts->on_pcm && s->tts->on_pcm((const uint8_t *)s->pcm_24k.data, s->pcm_24k.len, s->tts->on_pcm_ctx) != 0) {
        return -1;
    }
    return 0;
}

static void *openai_tts_worker(void *arg) {
    cs_tts *t = (cs_tts *)arg;
    const char *api_key = t->cfg->tts_api_key[0] ? t->cfg->tts_api_key : t->cfg->llm_api_key;
    const char *fmt = t->cfg->tts_format[0] ? t->cfg->tts_format : "wav";
    int is_wav = (strcmp(fmt, "wav") == 0);

    char url[600];
    size_t blen = strlen(t->cfg->tts_url);
    if (strstr(t->cfg->tts_url, "/audio/speech")) {
        snprintf(url, sizeof(url), "%s", t->cfg->tts_url);
    } else if (blen > 0 && t->cfg->tts_url[blen - 1] == '/') {
        snprintf(url, sizeof(url), "%saudio/speech", t->cfg->tts_url);
    } else {
        snprintf(url, sizeof(url), "%s/audio/speech", t->cfg->tts_url);
    }

    char auth[384];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    cs_header hdrs[1] = {{"Authorization", auth}};

    while (1) {
        char *clause = NULL;
        pthread_mutex_lock(&t->mu);
        while (!t->aborted && !t->failed && !(t->cancel && *t->cancel) &&
               t->q_count == 0 && !t->input_closed) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&t->cv, &t->mu, &ts);
        }
        if (t->aborted || t->failed || (t->cancel && *t->cancel)) {
            pthread_mutex_unlock(&t->mu);
            break;
        }
        clause = queue_pop_nonblock_locked(t);
        int done = (!clause && t->input_closed);
        pthread_mutex_unlock(&t->mu);
        if (done) break;
        if (!clause) continue;

        cs_buf body;
        cs_buf_init(&body);
        cs_buf_puts(&body, "{\"model\":");
        cs_buf_append_json_str(&body, t->cfg->tts_model);
        cs_buf_puts(&body, ",\"input\":");
        cs_buf_append_json_str(&body, clause);
        cs_buf_puts(&body, ",\"voice\":");
        cs_buf_append_json_str(&body, t->cfg->tts_voice);
        cs_buf_puts(&body, ",\"response_format\":");
        cs_buf_append_json_str(&body, fmt);
        if (!is_wav) {
            cs_buf_printf(&body, ",\"sample_rate\":%d",
                          t->cfg->tts_sample_rate > 0 ? t->cfg->tts_sample_rate : 24000);
        }
        cs_buf_putc(&body, '}');
        free(clause);

        openai_tts_stream_ctx sctx;
        memset(&sctx, 0, sizeof(sctx));
        sctx.tts = t;
        sctx.is_wav = is_wav;
        cs_wav_stripper_init(&sctx.stripper);
        if (!is_wav) {
            cs_resampler_reset(&sctx.resampler,
                               t->cfg->tts_sample_rate > 0 ? t->cfg->tts_sample_rate : 24000, 1);
            sctx.resampler_inited = 1;
        }
        cs_buf_init(&sctx.raw_pcm);
        cs_buf_init(&sctx.pcm_24k);

        cs_http_result hres;
        int rc = cs_http_post_stream(url, hdrs, 1, "application/json",
                                     body.data, body.len,
                                     t->cfg->tts_timeout_ms > 0 ? t->cfg->tts_timeout_ms : 15000,
                                     t->cancel, openai_tts_chunk_cb, &sctx, &hres);
        cs_buf_free(&body);
        cs_wav_stripper_free(&sctx.stripper);
        cs_buf_free(&sctx.raw_pcm);
        cs_buf_free(&sctx.pcm_24k);

        if (hres.cancelled || t->aborted || (t->cancel && *t->cancel)) break;
        if (rc != 0 || hres.status_code != 200) {
            pthread_mutex_lock(&t->mu);
            t->failed = 1;
            if (!t->err[0]) {
                snprintf(t->err, sizeof(t->err), "HTTP TTS %d %s", hres.status_code, hres.err);
            }
            pthread_mutex_unlock(&t->mu);
            break;
        }
    }

    pthread_mutex_lock(&t->mu);
    t->active = 0;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    return NULL;
}

void cs_tts_init(cs_tts *t, const cs_config *cfg) {
    memset(t, 0, sizeof(*t));
    t->cfg = cfg;
    t->is_openai = (strcmp(cfg->tts_provider, "openai_http") == 0);
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);
}

void cs_tts_destroy(cs_tts *t) {
    cs_tts_abort(t);
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->mu);
}

int cs_tts_begin(cs_tts *t, volatile sig_atomic_t *cancel, cs_pcm24k_cb on_pcm, void *ctx) {
    cs_tts_abort(t);
    pthread_mutex_lock(&t->mu);
    t->cancel = cancel;
    t->on_pcm = on_pcm;
    t->on_pcm_ctx = ctx;
    t->active = 1;
    t->input_closed = 0;
    t->aborted = 0;
    t->failed = 0;
    t->total_pcm_bytes = 0;
    t->err[0] = '\0';
    queue_clear_locked(t);
    pthread_mutex_unlock(&t->mu);

    void *(*fn)(void *) = t->is_openai ? openai_tts_worker : volc_tts_worker;
    if (pthread_create(&t->th, NULL, fn, t) != 0) {
        pthread_mutex_lock(&t->mu);
        t->active = 0;
        pthread_mutex_unlock(&t->mu);
        return -1;
    }
    t->th_started = 1;
    return 0;
}

int cs_tts_feed(cs_tts *t, const char *clause) {
    if (!t || !clause || !*clause) return 0;
    pthread_mutex_lock(&t->mu);
    while (!t->aborted && !t->input_closed && !t->failed &&
           !(t->cancel && *t->cancel) && t->q_count >= CS_TTS_MAX_QUEUE) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&t->cv, &t->mu, &ts);
    }
    if (t->aborted || t->input_closed || t->failed || (t->cancel && *t->cancel)) {
        pthread_mutex_unlock(&t->mu);
        return -1;
    }
    char *copy = strdup(clause);
    if (!copy) {
        pthread_mutex_unlock(&t->mu);
        return -1;
    }
    t->queue[t->q_tail] = copy;
    t->q_tail = (t->q_tail + 1) % CS_TTS_MAX_QUEUE;
    t->q_count++;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    return 0;
}

int cs_tts_finish(cs_tts *t, int timeout_ms, char *err_out, size_t err_cap) {
    if (err_out && err_cap > 0) err_out[0] = '\0';
    pthread_mutex_lock(&t->mu);
    t->input_closed = 1;
    pthread_cond_broadcast(&t->cv);
    int64_t deadline = cs_now_ms() + (timeout_ms > 0 ? timeout_ms : 20000);
    while (t->active && !(t->cancel && *t->cancel)) {
        int64_t left = deadline - cs_now_ms();
        if (left <= 0) {
            t->aborted = 1;
            snprintf(t->err, sizeof(t->err), "TTS finish timeout");
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int slice = left > 100 ? 100 : (int)left;
        ts.tv_nsec += (long)slice * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&t->cv, &t->mu, &ts);
    }
    int failed = t->failed;
    if (err_out && err_cap > 0 && t->err[0]) {
        snprintf(err_out, err_cap, "%s", t->err);
    }
    pthread_mutex_unlock(&t->mu);

    if (t->th_started) {
        pthread_join(t->th, NULL);
        t->th_started = 0;
    }
    return failed ? -1 : 0;
}

void cs_tts_abort(cs_tts *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    t->aborted = 1;
    t->input_closed = 1;
    queue_clear_locked(t);
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    if (t->th_started) {
        pthread_join(t->th, NULL);
        t->th_started = 0;
    }
}

int cs_tts_check(const cs_config *cfg, char *err, size_t err_cap) {
    const char *api_key = cfg->tts_api_key[0] ? cfg->tts_api_key : cfg->asr_api_key;
    if (strcmp(cfg->tts_provider, "openai_http") == 0) {
        if (!cfg->tts_url[0]) {
            snprintf(err, err_cap, "OpenAI TTS URL missing");
            return -1;
        }
        return 0;
    }
    char conn_id[37];
    cs_uuid_v4(conn_id);
    cs_header hdrs[4];
    size_t nh = 0;
    if (api_key[0]) {
        hdrs[nh++] = (cs_header){"X-Api-Key", api_key};
    } else {
        snprintf(err, err_cap, "TTS API Key missing");
        return -1;
    }
    hdrs[nh++] = (cs_header){"X-Api-Resource-Id",
                             cfg->tts_model[0] ? cfg->tts_model : "seed-tts-2.0"};
    hdrs[nh++] = (cs_header){"X-Api-Connect-Id", conn_id};

    cs_ws ws;
    if (cs_ws_connect(&ws, cfg->tts_url, hdrs, nh, 5000, NULL) != 0) {
        snprintf(err, err_cap, "%s", ws.err);
        return -1;
    }
    cs_ws_close(&ws);
    return 0;
}
