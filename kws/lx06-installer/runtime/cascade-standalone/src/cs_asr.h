#ifndef CS_ASR_H
#define CS_ASR_H

#include "cs_common.h"
#include "cs_tls.h"
#include <pthread.h>

typedef struct {
    int ok;
    int cancelled;
    int audio_ms;
    char text[2048];
    char err[256];
} cs_asr_result;

typedef struct {
    const cs_config *cfg;
    int is_openai;
    volatile sig_atomic_t *cancel;

    /* Shared state */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int active;
    int ws_open;
    int finished;
    int failed;
    int definite_seen;
    int finish_requested;
    uint64_t total_audio_ms;
    char latest_text[2048];
    char err[256];

    /* Buffered PCM (pre-open for volc_sauc, or full utterance for openai_http) */
    cs_buf pcm_buf;

    /* volc_sauc worker thread */
    pthread_t th;
    int th_started;
    cs_ws ws;
} cs_asr;

void cs_asr_init(cs_asr *a, const cs_config *cfg);
void cs_asr_destroy(cs_asr *a);

/* Start a new ASR turn. Non-blocking for volc_sauc (connects in background thread). */
int cs_asr_begin(cs_asr *a, volatile sig_atomic_t *cancel);
void cs_asr_feed(cs_asr *a, const int16_t *samples, size_t count);
int cs_asr_has_definite(cs_asr *a);
void cs_asr_get_latest_text(cs_asr *a, char *out, size_t cap);
int cs_asr_finish(cs_asr *a, int timeout_ms, cs_asr_result *out);
void cs_asr_abort(cs_asr *a);

/* Quick handshake check for --check mode. Returns 0 on success. */
int cs_asr_check(const cs_config *cfg, char *err, size_t err_cap);

#endif /* CS_ASR_H */
