#ifndef CS_TURN_H
#define CS_TURN_H

#include "cs_audio_mcp.h"
#include "cs_common.h"
#include "cs_llm.h"
#include "cs_text.h"
#include "cs_tts.h"

#include <pthread.h>

typedef struct {
    const cs_config *cfg;
    cs_llm *llm;
    cs_tts *tts;
    cs_player *player;
    volatile sig_atomic_t *global_stop;

    pthread_mutex_t mu;
    pthread_t th;
    int th_started;
    int active;
    int done;
    int end_dialog;
    uint64_t reply_serial;
    volatile sig_atomic_t cancel;

    char user_text[2048];
    char spoken_text[2048];
    int64_t finished_ms;
} cs_turn;

void cs_turn_init(cs_turn *t, const cs_config *cfg, cs_llm *llm, cs_tts *tts,
                  cs_player *player, volatile sig_atomic_t *global_stop);
void cs_turn_destroy(cs_turn *t);

int cs_turn_start(cs_turn *t, const char *user_text, uint64_t reply_serial);
void cs_turn_cancel(cs_turn *t);
void cs_turn_wait(cs_turn *t);
int cs_turn_is_active(cs_turn *t);
int cs_turn_poll_done(cs_turn *t, int *end_dialog_out);
void cs_turn_get_spoken(cs_turn *t, char *out, size_t cap, int64_t *finished_ms_out);

#endif /* CS_TURN_H */
