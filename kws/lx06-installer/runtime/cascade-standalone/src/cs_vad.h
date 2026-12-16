#ifndef CS_VAD_H
#define CS_VAD_H

#include "cs_common.h"

typedef enum {
    CS_VAD_NONE = 0,
    CS_VAD_SPEECH_START = 1,
    CS_VAD_ENDPOINT_SILENCE = 2,
    CS_VAD_MAX_DURATION = 3,
} cs_vad_event;

typedef struct {
    int sample_rate_hz;
    float min_speech_rms;
    float speech_multiplier;
    float silence_multiplier;
    int min_speech_ms;
    int short_silence_ms;
    int long_silence_ms;
    int max_utterance_ms;

    int speech_started;
    int in_speech;
    int elapsed_ms;
    int utterance_ms;
    int speech_ms;
    int consec_speech_ms;
    int silence_ms;
    float noise_floor_rms;
    float max_rms;
    int noise_initialized;
} cs_vad;

void cs_vad_init(cs_vad *v, int short_silence_ms, int long_silence_ms, int max_utterance_ms);
void cs_vad_reset(cs_vad *v);
cs_vad_event cs_vad_feed(cs_vad *v, const int16_t *samples, size_t count, int use_short_silence);

#endif /* CS_VAD_H */
