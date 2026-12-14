#ifndef CS_TTS_H
#define CS_TTS_H

#include "cs_common.h"
#include "cs_tls.h"
#include <pthread.h>

typedef int (*cs_pcm24k_cb)(const uint8_t *pcm, size_t len, void *ctx);

#define CS_TTS_MAX_QUEUE 16

typedef struct {
    const cs_config *cfg;
    int is_openai;
    volatile sig_atomic_t *cancel;
    cs_pcm24k_cb on_pcm;
    void *on_pcm_ctx;

    pthread_mutex_t mu;
    pthread_cond_t cv;
    int active;
    int input_closed;
    int aborted;
    int failed;
    size_t total_pcm_bytes;
    char err[256];

    /* Clause queue */
    char *queue[CS_TTS_MAX_QUEUE];
    size_t q_head;
    size_t q_tail;
    size_t q_count;

    pthread_t th;
    int th_started;
} cs_tts;

void cs_tts_init(cs_tts *t, const cs_config *cfg);
void cs_tts_destroy(cs_tts *t);

int cs_tts_begin(cs_tts *t, volatile sig_atomic_t *cancel, cs_pcm24k_cb on_pcm, void *ctx);
int cs_tts_feed(cs_tts *t, const char *clause);
int cs_tts_finish(cs_tts *t, int timeout_ms, char *err_out, size_t err_cap);
void cs_tts_abort(cs_tts *t);

int cs_tts_check(const cs_config *cfg, char *err, size_t err_cap);

#endif /* CS_TTS_H */
