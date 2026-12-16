#ifndef CS_TEXT_H
#define CS_TEXT_H

#include "cs_common.h"

/* ---- Local intent classification ---- */
typedef enum {
    CS_INTENT_PASS_THROUGH = 0,
    CS_INTENT_NOISE = 1,
    CS_INTENT_EXIT = 2,
    CS_INTENT_VOLUME_UP = 3,
    CS_INTENT_VOLUME_DOWN = 4,
} cs_intent_kind;

cs_intent_kind cs_classify_local_intent(const char *asr_text, const char *goodbye_words);

/* ---- Text cleaning (Markdown/URL/Emoji/SenseVoice tags) ---- */
void cs_clean_text(const char *raw, cs_buf *out);
void cs_clean_transcript(const char *raw, cs_buf *out);

/* ---- Streaming sentence splitter for low-latency TTS ---- */
typedef void (*cs_clause_cb)(const char *clause, void *ctx);

typedef struct {
    size_t first_min_chars;
    size_t next_min_chars;
    size_t max_clause_chars;
    size_t emitted_count;
    cs_buf buf;
} cs_splitter;

void cs_splitter_init(cs_splitter *sp);
void cs_splitter_reset(cs_splitter *sp);
void cs_splitter_free(cs_splitter *sp);
void cs_splitter_feed(cs_splitter *sp, const char *delta, cs_clause_cb cb, void *ctx);
void cs_splitter_flush(cs_splitter *sp, cs_clause_cb cb, void *ctx);

/* ---- Streaming WAV header stripper + linear resampler to 24kHz mono S16_LE ---- */
typedef struct {
    int header_parsed;
    int error;
    int sample_rate;
    int channels;
    int bits_per_sample;
    cs_buf hdr_buf;
} cs_wav_stripper;

void cs_wav_stripper_init(cs_wav_stripper *w);
void cs_wav_stripper_free(cs_wav_stripper *w);
/* Returns 0 on ok, -1 on unsupported WAV format. Emits raw PCM into out_pcm. */
int cs_wav_stripper_feed(cs_wav_stripper *w, const uint8_t *data, size_t len, cs_buf *out_pcm);

typedef struct {
    int src_rate;
    int src_channels;
    double step;
    double phase;
    int16_t prev_sample;
    int has_prev;
    int has_odd_byte;
    uint8_t odd_byte;
} cs_resampler;

void cs_resampler_reset(cs_resampler *r, int src_rate, int src_channels);
void cs_resampler_process(cs_resampler *r, const uint8_t *in_pcm, size_t in_len, cs_buf *out_24k);

#endif /* CS_TEXT_H */
