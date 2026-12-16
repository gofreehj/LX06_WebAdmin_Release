#ifndef CS_AUDIO_MCP_H
#define CS_AUDIO_MCP_H

#include "cs_common.h"
#include <pthread.h>

/* ---- LX06 Dialog Light API v1 ---- */
enum {
    CS_LIGHT_END = 0,
    CS_LIGHT_WAKE = 1,
    CS_LIGHT_LISTENING = 2,
    CS_LIGHT_THINKING = 3,
    CS_LIGHT_SPEAKING = 4,
    CS_LIGHT_INTERRUPTED = 5,
};

int cs_dialog_light(int state);

/* ---- Hardware helpers ---- */
void cs_mphelper_pause(void);
int cs_volume_adjust(int direction);
void cs_say_local_notice(const char *text);

/* ---- Native greeting.cache playback ---- */
/* Plays cached WAV greeting if matching greeting_text. Returns 1 if played, 0 otherwise. */
int cs_play_local_greeting(const cs_config *cfg, volatile sig_atomic_t *cancel);

/* ---- Bounded 24kHz mono S16_LE async playback pipe (aplay) ---- */
typedef struct cs_pcm_chunk {
    struct cs_pcm_chunk *next;
    size_t len;
    uint8_t data[];
} cs_pcm_chunk;

typedef void (*cs_player_ref_cb)(const uint8_t *pcm, size_t len, unsigned sample_rate, void *ctx);

typedef struct {
    char alsa_device[64];
    int enabled;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pid_t aplay_pid;
    int aplay_fd;
    int playing;
    int64_t tail_mute_until_ms;
    int tail_mute_ms;
    size_t bytes_written;
    cs_player_ref_cb ref_cb;
    void *ref_ctx;

    /* Async PCM queue so TTS WS thread never stalls on aplay pipe backpressure */
    cs_pcm_chunk *q_head;
    cs_pcm_chunk *q_tail;
    size_t q_bytes;
    int q_eof;
    int q_abort;
    int th_started;
    int th_done;
    pthread_t th;
} cs_player;

void cs_player_init(cs_player *p, const cs_config *cfg);
void cs_player_set_ref_cb(cs_player *p, cs_player_ref_cb cb, void *ctx);
void cs_player_destroy(cs_player *p);
int cs_player_write_pcm(cs_player *p, const uint8_t *pcm, size_t len);
void cs_player_drain(cs_player *p, volatile sig_atomic_t *cancel);
void cs_player_interrupt(cs_player *p);
int cs_player_is_playing(cs_player *p);
int cs_player_is_muted(cs_player *p);

/* ---- Processed-mic FIFO reader (16kHz mono S16_LE + gain) ---- */
typedef struct {
    int fd;
    double gain_linear;
} cs_mic;

int cs_mic_open(cs_mic *m, const cs_config *cfg, int timeout_ms, volatile sig_atomic_t *cancel);
/* Reads up to nsamples (16kHz mono int16). Returns samples read, 0 on timeout, -1 on EOF/err. */
int cs_mic_read(cs_mic *m, int16_t *out, size_t max_samples, int timeout_ms, volatile sig_atomic_t *cancel);
void cs_mic_close(cs_mic *m);

/* ---- Dynamic LX06 Local MCP Registry & Execution ---- */
enum {
    CS_MCP_HOME = 1,
    CS_MCP_MUSIC = 2,
    CS_MCP_GENERIC = 3,
};

#define CS_MAX_MCP 16

typedef struct {
    int kind;
    char script[65];
    char path[256];
    char tool_name[68];
    char openai_name[68];
    char description[512];
    int has_channel_words;
    int xiaoai_reply_native;
    int music_skip_title;
} cs_mcp_entry;

typedef struct {
    cs_mcp_entry entries[CS_MAX_MCP];
    int count;
    int has_home;
    int has_music;
} cs_mcp_registry;

void cs_mcp_discover(cs_mcp_registry *reg, const cs_config *cfg);

/* Execute a tool call (mijia_control, music_control, volume_control, or generic MCP).
 * Formats output with rc134 parity (brief-play hint, mijia rewrite, query_message).
 * Sets *end_dialog_out = 1 if MCP requested ending the dialogue. */
int cs_mcp_execute(const cs_mcp_registry *reg,
                   const cs_config *cfg,
                   const char *openai_name,
                   const char *args_json,
                   cs_buf *result_out,
                   int *end_dialog_out);

#endif /* CS_AUDIO_MCP_H */
