#include "cs_vad.h"

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void cs_vad_init(cs_vad *v, int short_silence_ms, int long_silence_ms, int max_utterance_ms) {
    memset(v, 0, sizeof(*v));
    v->sample_rate_hz = 16000;
    v->min_speech_rms = 280.0f;
    v->speech_multiplier = 2.6f;
    v->silence_multiplier = 1.6f;
    v->min_speech_ms = 150;
    v->short_silence_ms = short_silence_ms > 0 ? short_silence_ms : 450;
    v->long_silence_ms = long_silence_ms > 0 ? long_silence_ms : 650;
    v->max_utterance_ms = max_utterance_ms > 0 ? max_utterance_ms : 15000;
    cs_vad_reset(v);
}

void cs_vad_reset(cs_vad *v) {
    v->speech_started = 0;
    v->in_speech = 0;
    v->elapsed_ms = 0;
    v->utterance_ms = 0;
    v->speech_ms = 0;
    v->consec_speech_ms = 0;
    v->silence_ms = 0;
    v->noise_floor_rms = 80.0f;
    v->max_rms = 0.0f;
    v->noise_initialized = 0;
}

cs_vad_event cs_vad_feed(cs_vad *v, const int16_t *samples, size_t count, int use_short_silence) {
    if (!v || !samples || count == 0) return CS_VAD_NONE;

    int frame_ms = (int)((count * 1000u) / (size_t)v->sample_rate_hz);
    if (frame_ms < 1) frame_ms = 1;
    v->elapsed_ms += frame_ms;

    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double s = (double)samples[i];
        sum_sq += s * s;
    }
    float rms = (float)cs_sqrt(sum_sq / (double)count);
    if (rms > v->max_rms) v->max_rms = rms;

    if (!v->noise_initialized) {
        v->noise_floor_rms = clampf(rms, 20.0f, 300.0f);
        v->noise_initialized = 1;
    }

    float start_thresh = v->noise_floor_rms * v->speech_multiplier;
    if (start_thresh < v->min_speech_rms) start_thresh = v->min_speech_rms;
    float keep_thresh = v->noise_floor_rms * v->silence_multiplier;
    if (keep_thresh < v->min_speech_rms * 0.65f) keep_thresh = v->min_speech_rms * 0.65f;

    int is_voice = v->in_speech ? (rms >= keep_thresh) : (rms >= start_thresh);
    cs_vad_event ev = CS_VAD_NONE;

    if (v->speech_started) {
        v->utterance_ms += frame_ms;
    }

    if (is_voice) {
        v->in_speech = 1;
        v->silence_ms = 0;
        v->consec_speech_ms += frame_ms;
        v->speech_ms += frame_ms;
        if (!v->speech_started && v->consec_speech_ms >= v->min_speech_ms) {
            v->speech_started = 1;
            v->utterance_ms = v->consec_speech_ms;
            ev = CS_VAD_SPEECH_START;
        }
    } else {
        v->in_speech = 0;
        v->consec_speech_ms = 0;
        float alpha = v->speech_started ? 0.03f : 0.12f;
        v->noise_floor_rms = clampf(v->noise_floor_rms * (1.0f - alpha) + rms * alpha, 40.0f, 1200.0f);
        if (v->speech_started) {
            v->silence_ms += frame_ms;
            int target = use_short_silence ? v->short_silence_ms : v->long_silence_ms;
            if (v->silence_ms >= target) {
                return CS_VAD_ENDPOINT_SILENCE;
            }
        }
    }

    if (v->speech_started && v->utterance_ms >= v->max_utterance_ms) {
        return CS_VAD_MAX_DURATION;
    }
    return ev;
}
