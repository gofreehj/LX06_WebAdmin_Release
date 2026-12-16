#define _GNU_SOURCE
#include "cs_asr.h"
#include "cs_text.h"

#define XZ_JSON_MAX_TOKENS 4096
#include "../../doubao/src/json.h"

#include <unistd.h>

#define SAUC_HDR0 0x11u
#define SAUC_MSG_FULL_CLIENT 0x1u
#define SAUC_MSG_AUDIO_ONLY 0x2u
#define SAUC_MSG_FULL_SERVER 0x9u
#define SAUC_MSG_ERROR 0xFu

#define SAUC_FLAG_NONE 0x0u
#define SAUC_FLAG_HAS_SEQ 0x1u
#define SAUC_FLAG_LAST_NO_SEQ 0x2u
#define SAUC_FLAG_LAST_WITH_SEQ 0x3u

#define SAUC_SER_RAW 0x0u
#define SAUC_SER_JSON 0x1u
#define SAUC_COMP_NONE 0x0u
#define SAUC_COMP_GZIP 0x1u

#define SAUC_CHUNK_BYTES 3200u /* 100ms @ 16kHz mono S16_LE */
#define OPENAI_MAX_CAPTURE_BYTES (16000u * 2u * 16u) /* 16s */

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

static void write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void sauc_build_full_req(cs_buf *out) {
    static const char *kJson =
        "{\"user\":{\"uid\":\"lx06_cascade_standalone\"},"
        "\"audio\":{\"format\":\"pcm\",\"rate\":16000,\"bits\":16,\"channel\":1},"
        "\"request\":{\"model_name\":\"bigmodel\",\"enable_itn\":true,"
        "\"enable_punc\":true,\"result_type\":\"single\"}}";
    size_t jlen = strlen(kJson);
    cs_buf_clear(out);
    uint8_t h[4] = {SAUC_HDR0, (uint8_t)((SAUC_MSG_FULL_CLIENT << 4) | SAUC_FLAG_NONE),
                    (uint8_t)((SAUC_SER_JSON << 4) | SAUC_COMP_NONE), 0x00};
    cs_buf_append(out, h, 4);
    append_be32(out, (uint32_t)jlen);
    cs_buf_append(out, kJson, jlen);
}

static void sauc_build_audio_req(cs_buf *out, const uint8_t *pcm, size_t len, int is_last) {
    cs_buf_clear(out);
    uint8_t flag = is_last ? SAUC_FLAG_LAST_NO_SEQ : SAUC_FLAG_NONE;
    uint8_t h[4] = {SAUC_HDR0, (uint8_t)((SAUC_MSG_AUDIO_ONLY << 4) | flag),
                    (uint8_t)((SAUC_SER_RAW << 4) | SAUC_COMP_NONE), 0x00};
    cs_buf_append(out, h, 4);
    append_be32(out, (uint32_t)len);
    if (pcm && len > 0) cs_buf_append(out, pcm, len);
}

static void sauc_parse_server_payload(cs_asr *a, const char *json, size_t len) {
    xz_json_doc *doc = (xz_json_doc *)calloc(1, sizeof(*doc));
    if (!doc) return;
    if (xz_json_parse(doc, json, len) == 0) {
        int res = xz_json_object_get(doc, 0, "result");
        if (res >= 0 && doc->tokens[res].type == XZ_JSON_OBJECT) {
            char txt[2048];
            if (xz_json_get_string(doc, res, "text", txt, sizeof(txt)) == 0 && txt[0]) {
                pthread_mutex_lock(&a->mu);
                snprintf(a->latest_text, sizeof(a->latest_text), "%s", txt);
                pthread_mutex_unlock(&a->mu);
            }
            int utt = xz_json_object_get(doc, res, "utterances");
            if (utt >= 0 && doc->tokens[utt].type == XZ_JSON_ARRAY) {
                for (int c = doc->tokens[utt].first_child; c >= 0; c = doc->tokens[c].next_sibling) {
                    if (doc->tokens[c].type != XZ_JSON_OBJECT) continue;
                    int def = xz_json_object_get(doc, c, "definite");
                    if (def >= 0 && doc->tokens[def].type == XZ_JSON_PRIMITIVE) {
                        size_t dlen = doc->tokens[def].end - doc->tokens[def].start;
                        if (dlen == 4 && memcmp(json + doc->tokens[def].start, "true", 4) == 0) {
                            pthread_mutex_lock(&a->mu);
                            a->definite_seen = 1;
                            pthread_mutex_unlock(&a->mu);
                            break;
                        }
                    }
                }
            }
        }
    }
    free(doc);
}

static void *sauc_thread_fn(void *arg) {
    cs_asr *a = (cs_asr *)arg;
    char req_id[37];
    cs_uuid_v4(req_id);

    cs_header hdrs[4];
    size_t nh = 0;
    if (!a->cfg->asr_api_key[0]) {
        pthread_mutex_lock(&a->mu);
        a->failed = 1;
        a->finished = 1;
        snprintf(a->err, sizeof(a->err), "SAUC ASR API Key missing");
        pthread_cond_broadcast(&a->cv);
        pthread_mutex_unlock(&a->mu);
        return NULL;
    }
    hdrs[nh++] = (cs_header){"X-Api-Key", a->cfg->asr_api_key};
    hdrs[nh++] = (cs_header){"X-Api-Resource-Id",
                             a->cfg->asr_model[0] ? a->cfg->asr_model : "volc.seedasr.sauc.duration"};
    hdrs[nh++] = (cs_header){"X-Api-Request-Id", req_id};

    if (cs_ws_connect(&a->ws, a->cfg->asr_url, hdrs, nh, 6000, a->cancel) != 0) {
        pthread_mutex_lock(&a->mu);
        a->failed = 1;
        a->finished = 1;
        snprintf(a->err, sizeof(a->err), "SAUC connect failed: %s", a->ws.err);
        pthread_cond_broadcast(&a->cv);
        pthread_mutex_unlock(&a->mu);
        return NULL;
    }

    cs_buf frame;
    cs_buf_init(&frame);
    sauc_build_full_req(&frame);
    if (cs_ws_send_binary(&a->ws, frame.data, frame.len) != 0) {
        pthread_mutex_lock(&a->mu);
        a->failed = 1;
        a->finished = 1;
        snprintf(a->err, sizeof(a->err), "SAUC full request send failed");
        pthread_cond_broadcast(&a->cv);
        pthread_mutex_unlock(&a->mu);
        cs_buf_free(&frame);
        cs_ws_close(&a->ws);
        return NULL;
    }

    pthread_mutex_lock(&a->mu);
    a->ws_open = 1;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);

    int sent_last = 0;
    cs_buf rx, gunzipped;
    cs_buf_init(&rx);
    cs_buf_init(&gunzipped);

    while (1) {
        if (a->cancel && *a->cancel) break;

        /* 1. Drain outbound PCM chunks */
        while (!sent_last) {
            uint8_t chunk[SAUC_CHUNK_BYTES];
            size_t take = 0;
            int send_last_now = 0;

            pthread_mutex_lock(&a->mu);
            if (!a->active || a->finished) {
                pthread_mutex_unlock(&a->mu);
                goto done;
            }
            if (a->pcm_buf.len >= SAUC_CHUNK_BYTES) {
                memcpy(chunk, a->pcm_buf.data, SAUC_CHUNK_BYTES);
                take = SAUC_CHUNK_BYTES;
                size_t rem = a->pcm_buf.len - SAUC_CHUNK_BYTES;
                if (rem > 0) memmove(a->pcm_buf.data, a->pcm_buf.data + SAUC_CHUNK_BYTES, rem);
                a->pcm_buf.len = rem;
            } else if (a->finish_requested) {
                take = a->pcm_buf.len;
                if (take > 0) memcpy(chunk, a->pcm_buf.data, take);
                a->pcm_buf.len = 0;
                send_last_now = 1;
            }
            pthread_mutex_unlock(&a->mu);

            if (take > 0 || send_last_now) {
                sauc_build_audio_req(&frame, take > 0 ? chunk : NULL, take, send_last_now);
                if (cs_ws_send_binary(&a->ws, frame.data, frame.len) != 0) {
                    pthread_mutex_lock(&a->mu);
                    a->failed = 1;
                    a->finished = 1;
                    snprintf(a->err, sizeof(a->err), "SAUC audio send failed");
                    pthread_cond_broadcast(&a->cv);
                    pthread_mutex_unlock(&a->mu);
                    goto done;
                }
                if (send_last_now) {
                    sent_last = 1;
                    break;
                }
            } else {
                break;
            }
        }

        /* 2. Poll inbound server frames (40ms slice so outbound stays snappy) */
        int rc = cs_ws_recv(&a->ws, &rx, 40, a->cancel);
        if (rc == CS_WS_TIMEOUT) continue;
        if (rc == CS_WS_CLOSED) {
            pthread_mutex_lock(&a->mu);
            a->finished = 1;
            pthread_cond_broadcast(&a->cv);
            pthread_mutex_unlock(&a->mu);
            break;
        }
        if (rc < 0) {
            pthread_mutex_lock(&a->mu);
            if (!a->finished && !(a->cancel && *a->cancel)) {
                a->failed = 1;
                snprintf(a->err, sizeof(a->err), "SAUC ws recv error%s%s",
                         a->ws.err[0] ? ": " : "", a->ws.err);
            }
            a->finished = 1;
            pthread_cond_broadcast(&a->cv);
            pthread_mutex_unlock(&a->mu);
            break;
        }
        if (rc == CS_WS_BINARY && rx.len >= 8) {
            const uint8_t *d = (const uint8_t *)rx.data;
            size_t hbytes = (size_t)(d[0] & 0x0Fu) * 4u;
            if (hbytes < 4 || rx.len < hbytes + 4) continue;
            uint8_t mtype = (uint8_t)((d[1] >> 4) & 0x0Fu);
            uint8_t flags = (uint8_t)(d[1] & 0x0Fu);
            uint8_t comp = (uint8_t)(d[2] & 0x0Fu);
            size_t off = hbytes;

            if (mtype == SAUC_MSG_ERROR && off + 8 <= rx.len) {
                uint32_t ecode = read_be32(d + off);
                uint32_t psize = read_be32(d + off + 4);
                off += 8;
                pthread_mutex_lock(&a->mu);
                a->failed = 1;
                a->finished = 1;
                snprintf(a->err, sizeof(a->err), "SAUC error %u: %.*s",
                         ecode, (int)(off + psize <= rx.len && psize < 160 ? psize : 0),
                         (const char *)(d + off));
                pthread_cond_broadcast(&a->cv);
                pthread_mutex_unlock(&a->mu);
                break;
            }
            if (mtype == SAUC_MSG_FULL_SERVER) {
                int is_last = 0;
                if (flags == SAUC_FLAG_HAS_SEQ || flags == SAUC_FLAG_LAST_WITH_SEQ) {
                    if (off + 4 > rx.len) continue;
                    int32_t seq = (int32_t)read_be32(d + off);
                    off += 4;
                    if (seq < 0 || flags == SAUC_FLAG_LAST_WITH_SEQ) is_last = 1;
                } else if (flags == SAUC_FLAG_LAST_NO_SEQ) {
                    is_last = 1;
                }
                if (off + 4 > rx.len) continue;
                uint32_t psize = read_be32(d + off);
                off += 4;
                if (off + psize > rx.len) continue;

                if (comp == SAUC_COMP_GZIP) {
                    if (cs_gunzip(d + off, psize, &gunzipped) == 0 && gunzipped.data) {
                        sauc_parse_server_payload(a, gunzipped.data, gunzipped.len);
                    }
                } else {
                    sauc_parse_server_payload(a, (const char *)(d + off), psize);
                }
                if (is_last) {
                    pthread_mutex_lock(&a->mu);
                    a->finished = 1;
                    pthread_cond_broadcast(&a->cv);
                    pthread_mutex_unlock(&a->mu);
                    break;
                }
            }
        }
    }

done:
    cs_buf_free(&frame);
    cs_buf_free(&rx);
    cs_buf_free(&gunzipped);
    cs_ws_close(&a->ws);
    return NULL;
}

void cs_asr_init(cs_asr *a, const cs_config *cfg) {
    memset(a, 0, sizeof(*a));
    a->cfg = cfg;
    a->is_openai = (strcmp(cfg->asr_provider, "openai_http") == 0);
    pthread_mutex_init(&a->mu, NULL);
    pthread_cond_init(&a->cv, NULL);
    cs_buf_init(&a->pcm_buf);
    a->ws.fd = -1;
}

void cs_asr_destroy(cs_asr *a) {
    cs_asr_abort(a);
    cs_buf_free(&a->pcm_buf);
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mu);
}

int cs_asr_begin(cs_asr *a, volatile sig_atomic_t *cancel) {
    cs_asr_abort(a);
    pthread_mutex_lock(&a->mu);
    a->cancel = cancel;
    a->active = 1;
    a->ws_open = 0;
    a->finished = 0;
    a->failed = 0;
    a->definite_seen = 0;
    a->finish_requested = 0;
    a->total_audio_ms = 0;
    a->latest_text[0] = '\0';
    a->err[0] = '\0';
    cs_buf_clear(&a->pcm_buf);
    pthread_mutex_unlock(&a->mu);

    if (!a->is_openai) {
        if (pthread_create(&a->th, NULL, sauc_thread_fn, a) != 0) {
            pthread_mutex_lock(&a->mu);
            a->active = 0;
            pthread_mutex_unlock(&a->mu);
            return -1;
        }
        a->th_started = 1;
    }
    return 0;
}

void cs_asr_feed(cs_asr *a, const int16_t *samples, size_t count) {
    if (!a || !samples || count == 0) return;
    pthread_mutex_lock(&a->mu);
    if (!a->active || a->finished || a->finish_requested) {
        pthread_mutex_unlock(&a->mu);
        return;
    }
    size_t nbytes = count * 2u;
    a->total_audio_ms += ((uint64_t)count * 1000ULL) / 16000ULL;
    if (a->is_openai) {
        if (a->pcm_buf.len < OPENAI_MAX_CAPTURE_BYTES) {
            size_t take = OPENAI_MAX_CAPTURE_BYTES - a->pcm_buf.len;
            if (nbytes < take) take = nbytes;
            cs_buf_append(&a->pcm_buf, samples, take);
        }
    } else {
        cs_buf_append(&a->pcm_buf, samples, nbytes);
        if (a->pcm_buf.len > 128000u) {
            size_t drop = a->pcm_buf.len - 128000u;
            memmove(a->pcm_buf.data, a->pcm_buf.data + drop, 128000u);
            a->pcm_buf.len = 128000u;
        }
    }
    pthread_mutex_unlock(&a->mu);
}

int cs_asr_has_definite(cs_asr *a) {
    if (!a) return 0;
    pthread_mutex_lock(&a->mu);
    int d = a->definite_seen;
    pthread_mutex_unlock(&a->mu);
    return d;
}

void cs_asr_get_latest_text(cs_asr *a, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    snprintf(out, cap, "%s", a->latest_text);
    pthread_mutex_unlock(&a->mu);
}

static int collect_http_cb(const uint8_t *data, size_t len, void *ctx) {
    cs_buf *b = (cs_buf *)ctx;
    if (b->len + len > 256u * 1024u) return -1;
    return cs_buf_append(b, data, len);
}

static int openai_asr_finish(cs_asr *a, int timeout_ms, cs_asr_result *out) {
    cs_buf pcm_copy;
    cs_buf_init(&pcm_copy);
    pthread_mutex_lock(&a->mu);
    a->active = 0;
    if (a->pcm_buf.len > 0) cs_buf_append(&pcm_copy, a->pcm_buf.data, a->pcm_buf.len);
    cs_buf_clear(&a->pcm_buf);
    pthread_mutex_unlock(&a->mu);

    if (a->cancel && *a->cancel) {
        out->cancelled = 1;
        snprintf(out->err, sizeof(out->err), "cancelled");
        cs_buf_free(&pcm_copy);
        return -1;
    }
    if (pcm_copy.len < 3200u) {
        out->ok = 1;
        cs_buf_free(&pcm_copy);
        return 0;
    }
    out->audio_ms = (int)(((uint64_t)pcm_copy.len * 1000ULL) / 32000ULL);

    /* Build 44-byte WAV header + multipart/form-data body */
    uint8_t wh[44];
    uint32_t dsize = (uint32_t)pcm_copy.len;
    memcpy(wh + 0, "RIFF", 4);
    write_le32(wh + 4, 36u + dsize);
    memcpy(wh + 8, "WAVE", 4);
    memcpy(wh + 12, "fmt ", 4);
    write_le32(wh + 16, 16u);
    write_le16(wh + 20, 1u);
    write_le16(wh + 22, 1u);
    write_le32(wh + 24, 16000u);
    write_le32(wh + 28, 32000u);
    write_le16(wh + 32, 2u);
    write_le16(wh + 34, 16u);
    memcpy(wh + 36, "data", 4);
    write_le32(wh + 40, dsize);

    const char *boundary = "----Lx06CascadeBoundary98765";
    cs_buf body;
    cs_buf_init(&body);
    cs_buf_printf(&body,
                  "--%s\r\n"
                  "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
                  "Content-Type: audio/wav\r\n\r\n",
                  boundary);
    cs_buf_append(&body, wh, 44);
    cs_buf_append(&body, pcm_copy.data, pcm_copy.len);
    cs_buf_printf(&body,
                  "\r\n--%s\r\n"
                  "Content-Disposition: form-data; name=\"model\"\r\n\r\n%s\r\n"
                  "--%s\r\n"
                  "Content-Disposition: form-data; name=\"language\"\r\n\r\nzh\r\n"
                  "--%s--\r\n",
                  boundary, a->cfg->asr_model, boundary, boundary);
    cs_buf_free(&pcm_copy);

    char url[600];
    size_t blen = strlen(a->cfg->asr_url);
    if (strstr(a->cfg->asr_url, "/audio/transcriptions")) {
        snprintf(url, sizeof(url), "%s", a->cfg->asr_url);
    } else if (blen > 0 && a->cfg->asr_url[blen - 1] == '/') {
        snprintf(url, sizeof(url), "%saudio/transcriptions", a->cfg->asr_url);
    } else {
        snprintf(url, sizeof(url), "%s/audio/transcriptions", a->cfg->asr_url);
    }

    char auth[384], ctype[128];
    snprintf(auth, sizeof(auth), "Bearer %s", a->cfg->asr_api_key);
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", boundary);
    cs_header hdrs[1] = {{"Authorization", auth}};

    cs_buf resp;
    cs_buf_init(&resp);
    cs_http_result hres;
    int rc = cs_http_post_stream(url, hdrs, 1, ctype, body.data, body.len,
                                 timeout_ms, a->cancel, collect_http_cb, &resp, &hres);
    cs_buf_free(&body);

    if (hres.cancelled || (a->cancel && *a->cancel)) {
        out->cancelled = 1;
        snprintf(out->err, sizeof(out->err), "cancelled");
        cs_buf_free(&resp);
        return -1;
    }
    if (rc != 0 || hres.status_code != 200) {
        snprintf(out->err, sizeof(out->err), "HTTP %d %s", hres.status_code, hres.err);
        cs_buf_free(&resp);
        return -1;
    }

    xz_json_doc *doc = (xz_json_doc *)calloc(1, sizeof(*doc));
    if (doc && resp.data && xz_json_parse(doc, resp.data, resp.len) == 0) {
        char raw[2048];
        if (xz_json_get_string(doc, 0, "text", raw, sizeof(raw)) == 0) {
            cs_buf cleaned;
            cs_buf_init(&cleaned);
            cs_clean_transcript(raw, &cleaned);
            snprintf(out->text, sizeof(out->text), "%s", cleaned.data ? cleaned.data : "");
            cs_buf_free(&cleaned);
            out->ok = 1;
        } else {
            snprintf(out->err, sizeof(out->err), "ASR JSON missing text");
        }
    } else {
        snprintf(out->err, sizeof(out->err), "ASR JSON parse failed");
    }
    free(doc);
    cs_buf_free(&resp);
    return out->ok ? 0 : -1;
}

int cs_asr_finish(cs_asr *a, int timeout_ms, cs_asr_result *out) {
    memset(out, 0, sizeof(*out));
    if (a->is_openai) {
        return openai_asr_finish(a, timeout_ms, out);
    }

    pthread_mutex_lock(&a->mu);
    if (!a->active) {
        pthread_mutex_unlock(&a->mu);
        snprintf(out->err, sizeof(out->err), "ASR not active");
        return -1;
    }
    a->finish_requested = 1;
    int64_t deadline = cs_now_ms() + timeout_ms;
    while (!a->finished && !(a->cancel && *a->cancel)) {
        int64_t left = deadline - cs_now_ms();
        if (left <= 0) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int slice = left > 100 ? 100 : (int)left;
        ts.tv_nsec += (long)slice * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&a->cv, &a->mu, &ts);
    }

    out->audio_ms = (int)a->total_audio_ms;
    if (a->cancel && *a->cancel) {
        out->cancelled = 1;
        snprintf(out->err, sizeof(out->err), "cancelled");
    } else if (a->failed) {
        snprintf(out->err, sizeof(out->err), "%s", a->err);
    } else if (a->latest_text[0]) {
        out->ok = 1;
        snprintf(out->text, sizeof(out->text), "%s", a->latest_text);
    } else if (!a->finished) {
        snprintf(out->err, sizeof(out->err), "SAUC final timeout");
    } else {
        out->ok = 1;
        out->text[0] = '\0';
    }
    a->active = 0;
    pthread_mutex_unlock(&a->mu);

    if (a->th_started) {
        pthread_join(a->th, NULL);
        a->th_started = 0;
    }
    return out->ok ? 0 : -1;
}

void cs_asr_abort(cs_asr *a) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    a->active = 0;
    a->finished = 1;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
    if (a->th_started) {
        pthread_join(a->th, NULL);
        a->th_started = 0;
    }
}

int cs_asr_check(const cs_config *cfg, char *err, size_t err_cap) {
    if (strcmp(cfg->asr_provider, "openai_http") == 0) {
        if (!cfg->asr_url[0] || !cfg->asr_api_key[0]) {
            snprintf(err, err_cap, "OpenAI ASR URL/Key missing");
            return -1;
        }
        return 0;
    }
    char req_id[37];
    cs_uuid_v4(req_id);
    cs_header hdrs[4];
    size_t nh = 0;
    if (cfg->asr_api_key[0]) {
        hdrs[nh++] = (cs_header){"X-Api-Key", cfg->asr_api_key};
    } else {
        snprintf(err, err_cap, "ASR API Key missing");
        return -1;
    }
    hdrs[nh++] = (cs_header){"X-Api-Resource-Id",
                             cfg->asr_model[0] ? cfg->asr_model : "volc.seedasr.sauc.duration"};
    hdrs[nh++] = (cs_header){"X-Api-Request-Id", req_id};

    cs_ws ws;
    if (cs_ws_connect(&ws, cfg->asr_url, hdrs, nh, 5000, NULL) != 0) {
        snprintf(err, err_cap, "%s", ws.err);
        return -1;
    }
    cs_ws_close(&ws);
    return 0;
}
