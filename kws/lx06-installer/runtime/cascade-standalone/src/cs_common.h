#ifndef CS_COMMON_H
#define CS_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- Monotonic clock ---- */
static inline int64_t cs_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

/* ---- Logging (aligned with doubao_watch.sh / xz_watch.sh Web88 semantic tags) ---- */
static inline void cs_dialog_log(const char *tag, const char *text) {
    if (!tag || !*tag || !text || !*text) return;
    char clean[1024];
    size_t out = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p && out < sizeof(clean) - 5;) {
        unsigned char ch = *p;
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (out && clean[out - 1] != ' ') clean[out++] = ' ';
            p++;
            continue;
        }
        if (ch < 0x20) {
            p++;
            continue;
        }
        if (ch >= 0x80) {
            size_t w = (ch >= 0xf0) ? 4 : (ch >= 0xe0) ? 3 : (ch >= 0xc0) ? 2 : 1;
            if (out + w >= sizeof(clean) - 1) break;
            for (size_t k = 0; k < w && p[k]; k++) clean[out++] = (char)p[k];
            p += w;
        } else {
            clean[out++] = (char)ch;
            p++;
        }
    }
    while (out && clean[out - 1] == ' ') out--;
    size_t start = 0;
    while (start < out && clean[start] == ' ') start++;
    if (start >= out) return;
    clean[out] = '\0';
    time_t now = time(NULL);
    struct tm tmv;
    char ts[32] = "";
    if (localtime_r(&now, &tmv)) {
        (void)strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S ", &tmv);
    }
    printf("%s[%s] %s\n", ts, tag, clean + start);
    fflush(stdout);
}

static inline void cs_dialog_logf(const char *tag, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    cs_dialog_log(tag, buf);
}

static inline void cs_log(const char *fmt, ...) {
    const char *dbg = getenv("CS_DEBUG");
    if (!dbg || strcmp(dbg, "1") != 0) return;
    va_list ap;
    fprintf(stderr, "cascade-standalone: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ---- Dynamic byte/string buffer ---- */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} cs_buf;

static inline void cs_buf_init(cs_buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static inline void cs_buf_free(cs_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static inline void cs_buf_clear(cs_buf *b) {
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

static inline int cs_buf_reserve(cs_buf *b, size_t extra) {
    if (b->oom) return -1;
    if (extra > (size_t)-1 - b->len - 1) {
        b->oom = 1;
        return -1;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need) {
        if (ncap > ((size_t)-1) / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = (char *)realloc(b->data, ncap);
    if (!p) {
        b->oom = 1;
        return -1;
    }
    b->data = p;
    b->cap = ncap;
    return 0;
}

static inline int cs_buf_append(cs_buf *b, const void *src, size_t n) {
    if (n == 0) {
        if (!b->data && cs_buf_reserve(b, 1) != 0) return -1;
        if (b->data) b->data[b->len] = '\0';
        return 0;
    }
    if (cs_buf_reserve(b, n) != 0) return -1;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

static inline int cs_buf_puts(cs_buf *b, const char *s) {
    return s ? cs_buf_append(b, s, strlen(s)) : 0;
}

static inline int cs_buf_putc(cs_buf *b, char c) {
    return cs_buf_append(b, &c, 1);
}

static inline int cs_buf_printf(cs_buf *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return -1;
    }
    if (cs_buf_reserve(b, (size_t)n) != 0) {
        va_end(ap2);
        return -1;
    }
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
    return 0;
}

static inline int cs_buf_append_json_str(cs_buf *b, const char *s) {
    if (cs_buf_putc(b, '"') != 0) return -1;
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
            unsigned char c = *p;
            if (c == '"') {
                if (cs_buf_append(b, "\\\"", 2) != 0) return -1;
            } else if (c == '\\') {
                if (cs_buf_append(b, "\\\\", 2) != 0) return -1;
            } else if (c == '\b') {
                if (cs_buf_append(b, "\\b", 2) != 0) return -1;
            } else if (c == '\f') {
                if (cs_buf_append(b, "\\f", 2) != 0) return -1;
            } else if (c == '\n') {
                if (cs_buf_append(b, "\\n", 2) != 0) return -1;
            } else if (c == '\r') {
                if (cs_buf_append(b, "\\r", 2) != 0) return -1;
            } else if (c == '\t') {
                if (cs_buf_append(b, "\\t", 2) != 0) return -1;
            } else if (c < 0x20) {
                if (cs_buf_printf(b, "\\u%04x", (unsigned)c) != 0) return -1;
            } else {
                if (cs_buf_putc(b, (char)c) != 0) return -1;
            }
        }
    }
    return cs_buf_putc(b, '"');
}

/* ---- Portable integer/double helpers (no -lm required) ---- */
static inline double cs_sqrt(double x) {
    if (x <= 0.0) return 0.0;
    double g = x;
    if (g < 1.0) g = 1.0;
    for (int i = 0; i < 24; ++i) {
        double next = 0.5 * (g + x / g);
        if (next == g) break;
        g = next;
    }
    return g;
}

static inline void cs_uuid_v4(char out[37]) {
    unsigned char r[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(r, 1, sizeof(r), f) != sizeof(r)) {
            memset(r, 0, sizeof(r));
        }
        fclose(f);
    } else {
        uint64_t t = (uint64_t)cs_now_ms();
        for (int i = 0; i < 16; ++i) {
            t = t * 6364136223846793005ULL + 1442695040888963407ULL;
            r[i] = (unsigned char)(t >> 32);
        }
    }
    r[6] = (unsigned char)((r[6] & 0x0Fu) | 0x40u);
    r[8] = (unsigned char)((r[8] & 0x3Fu) | 0x80u);
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7],
             r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* ---- Runtime configuration ---- */
typedef struct {
    /* ASR */
    char asr_provider[32];    /* "volc_sauc" | "openai_http" */
    char asr_url[512];
    char asr_api_key[320];
    char asr_model[128];      /* resource_id for volc_sauc, model for openai_http */

    /* LLM */
    char llm_base_url[512];
    char llm_api_key[320];
    char llm_model[128];
    char llm_extra_body[512];
    char system_prompt[1024];
    int llm_timeout_ms;
    int max_history_turns;
    int max_history_chars;
    int history_ttl_sec;

    /* TTS */
    char tts_provider[32];    /* "volc_bidi" | "openai_http" */
    char tts_url[512];
    char tts_api_key[320];
    char tts_model[128];      /* resource_id for volc_bidi, model for openai_http */
    char tts_voice[128];
    char tts_format[16];      /* "pcm" | "wav" */
    int tts_sample_rate;
    int tts_timeout_ms;

    /* Session & LX06 Audio */
    char mic_fifo[256];
    char apps_dir[256];
    char script_id[128];
    char mcp_scripts[2048];
    char greeting_text[256];
    char goodbye_words[512];
    char interrupt_words[512];
    char listen_end_word[64];
    char alsa_device[64];
    char ca_file[256];
    double input_gain_db;
    int barge_any;            /* 0 = keyword mode (control_asr), 1 = human speech mode */
    int barge_rms;            /* 400..8000, default 760 */
    int echo_protection;      /* 0 = standard, 1 = strong */
    int listen_pause_ms;      /* 0 = auto, or 1000..8000 */
    int trace_asr;            /* 0/1 debug ASR/barge trace */
    int idle_seconds;
    int tail_mute_ms;
    int max_seconds;
    int short_silence_ms;
    int long_silence_ms;
    int max_utterance_ms;
    int playback_enabled;
} cs_config;

#endif /* CS_COMMON_H */
