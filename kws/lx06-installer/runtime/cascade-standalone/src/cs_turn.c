#define _GNU_SOURCE
#include "cs_turn.h"

typedef struct {
    cs_turn *turn;
    cs_splitter splitter;
    int tts_started;
    int spoke_any;
} turn_pipe_ctx;

static int turn_is_cancelled(const cs_turn *t) {
    return t->cancel || (t->global_stop && *t->global_stop);
}

static int turn_tts_pcm_to_player(const uint8_t *pcm, size_t len, void *vctx) {
    turn_pipe_ctx *p = (turn_pipe_ctx *)vctx;
    if (turn_is_cancelled(p->turn)) return -1;
    if (!p->spoke_any) {
        p->spoke_any = 1;
        cs_dialog_light(CS_LIGHT_SPEAKING);
    }
    return cs_player_write_pcm(p->turn->player, pcm, len);
}

static void turn_splitter_clause_to_tts(const char *clause, void *vctx) {
    turn_pipe_ctx *p = (turn_pipe_ctx *)vctx;
    if (turn_is_cancelled(p->turn) || !clause || !*clause) return;
    if (!p->tts_started) {
        if (cs_tts_begin(p->turn->tts, &p->turn->cancel, turn_tts_pcm_to_player, p) == 0) {
            p->tts_started = 1;
        }
    }
    if (p->tts_started) {
        (void)cs_tts_feed(p->turn->tts, clause);
    }
}

static void turn_llm_delta_to_splitter(const char *delta, void *vctx) {
    turn_pipe_ctx *p = (turn_pipe_ctx *)vctx;
    if (turn_is_cancelled(p->turn) || !delta || !*delta) return;

    pthread_mutex_lock(&p->turn->mu);
    size_t cur = strlen(p->turn->spoken_text);
    size_t cap = sizeof(p->turn->spoken_text);
    if (cur + 1 < cap) {
        size_t add = strlen(delta);
        if (add > cap - 1 - cur) add = cap - 1 - cur;
        memcpy(p->turn->spoken_text + cur, delta, add);
        p->turn->spoken_text[cur + add] = '\0';
    }
    pthread_mutex_unlock(&p->turn->mu);

    cs_splitter_feed(&p->splitter, delta, turn_splitter_clause_to_tts, p);
}

static void *turn_worker_fn(void *arg) {
    cs_turn *t = (cs_turn *)arg;

    turn_pipe_ctx pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.turn = t;
    cs_splitter_init(&pctx.splitter);

    cs_llm_result lres;
    int lrc = cs_llm_stream_reply(t->llm, t->user_text, &t->cancel,
                                  turn_llm_delta_to_splitter, &pctx, &lres);
    if (lrc == 0 && !turn_is_cancelled(t)) {
        cs_splitter_flush(&pctx.splitter, turn_splitter_clause_to_tts, &pctx);
    }
    cs_splitter_free(&pctx.splitter);

    if (lrc != 0 && !lres.cancelled && !turn_is_cancelled(t)) {
        cs_dialog_logf("错误", "大模型响应失败：%s", lres.err);
        cs_say_local_notice("网络开小差了，请稍后再试。");
    } else if (lres.ok && lres.full_reply.data && lres.full_reply.data[0]) {
        pthread_mutex_lock(&t->mu);
        snprintf(t->spoken_text, sizeof(t->spoken_text), "%s", lres.full_reply.data);
        pthread_mutex_unlock(&t->mu);
        cs_dialog_log("回复", lres.full_reply.data);
    }

    if (pctx.tts_started) {
        if (turn_is_cancelled(t)) {
            cs_tts_abort(t->tts);
            cs_player_interrupt(t->player);
        } else {
            char terr[256] = "";
            if (cs_tts_finish(t->tts, t->cfg->tts_timeout_ms, terr, sizeof(terr)) != 0) {
                cs_dialog_logf("警告", "语音合成异常：%s", terr);
            }
            cs_player_drain(t->player, &t->cancel);
        }
    }

    int should_end = (!turn_is_cancelled(t) && lres.end_dialog) ? 1 : 0;
    cs_buf_free(&lres.full_reply);

    pthread_mutex_lock(&t->mu);
    t->end_dialog = should_end;
    t->finished_ms = cs_now_ms();
    t->done = 1;
    pthread_mutex_unlock(&t->mu);
    return NULL;
}

void cs_turn_init(cs_turn *t, const cs_config *cfg, cs_llm *llm, cs_tts *tts,
                  cs_player *player, volatile sig_atomic_t *global_stop) {
    memset(t, 0, sizeof(*t));
    t->cfg = cfg;
    t->llm = llm;
    t->tts = tts;
    t->player = player;
    t->global_stop = global_stop;
    pthread_mutex_init(&t->mu, NULL);
}

void cs_turn_destroy(cs_turn *t) {
    if (!t) return;
    cs_turn_cancel(t);
    cs_turn_wait(t);
    pthread_mutex_destroy(&t->mu);
}

int cs_turn_start(cs_turn *t, const char *user_text, uint64_t reply_serial) {
    if (!t || !user_text || !*user_text) return -1;
    cs_turn_wait(t);

    pthread_mutex_lock(&t->mu);
    t->active = 1;
    t->done = 0;
    t->end_dialog = 0;
    t->cancel = 0;
    t->reply_serial = reply_serial;
    t->finished_ms = 0;
    t->spoken_text[0] = '\0';
    snprintf(t->user_text, sizeof(t->user_text), "%s", user_text);
    pthread_mutex_unlock(&t->mu);

    if (pthread_create(&t->th, NULL, turn_worker_fn, t) != 0) {
        pthread_mutex_lock(&t->mu);
        t->active = 0;
        t->done = 1;
        pthread_mutex_unlock(&t->mu);
        return -1;
    }
    t->th_started = 1;
    return 0;
}

void cs_turn_cancel(cs_turn *t) {
    if (!t) return;
    t->cancel = 1;
    if (t->player) cs_player_interrupt(t->player);
}

void cs_turn_wait(cs_turn *t) {
    if (!t) return;
    if (t->th_started) {
        pthread_join(t->th, NULL);
        t->th_started = 0;
    }
    pthread_mutex_lock(&t->mu);
    t->active = 0;
    t->done = 0;
    pthread_mutex_unlock(&t->mu);
}

int cs_turn_is_active(cs_turn *t) {
    if (!t) return 0;
    pthread_mutex_lock(&t->mu);
    int a = t->active;
    pthread_mutex_unlock(&t->mu);
    return a;
}

int cs_turn_poll_done(cs_turn *t, int *end_dialog_out) {
    if (!t) return 0;
    pthread_mutex_lock(&t->mu);
    int is_done = (t->active && t->done);
    int ed = t->end_dialog;
    pthread_mutex_unlock(&t->mu);
    if (!is_done) return 0;
    cs_turn_wait(t);
    if (end_dialog_out) *end_dialog_out = ed;
    return 1;
}

void cs_turn_get_spoken(cs_turn *t, char *out, size_t cap, int64_t *finished_ms_out) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (finished_ms_out) *finished_ms_out = 0;
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    snprintf(out, cap, "%s", t->spoken_text);
    if (finished_ms_out) *finished_ms_out = t->finished_ms;
    pthread_mutex_unlock(&t->mu);
}
