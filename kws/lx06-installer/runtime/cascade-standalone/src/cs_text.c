#include "cs_text.h"

/* ---- UTF-8 codepoint decoder ---- */
static uint32_t next_cp(const char *s, size_t len, size_t *pos) {
    unsigned char c = (unsigned char)s[*pos];
    if (c < 0x80u) {
        (*pos)++;
        return c;
    }
    if ((c & 0xE0u) == 0xC0u && *pos + 1 < len) {
        uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6) |
                      ((unsigned char)s[*pos + 1] & 0x3Fu);
        *pos += 2;
        return cp;
    }
    if ((c & 0xF0u) == 0xE0u && *pos + 2 < len) {
        uint32_t cp = ((uint32_t)(c & 0x0Fu) << 12) |
                      ((uint32_t)((unsigned char)s[*pos + 1] & 0x3Fu) << 6) |
                      ((unsigned char)s[*pos + 2] & 0x3Fu);
        *pos += 3;
        return cp;
    }
    if ((c & 0xF8u) == 0xF0u && *pos + 3 < len) {
        uint32_t cp = ((uint32_t)(c & 0x07u) << 18) |
                      ((uint32_t)((unsigned char)s[*pos + 1] & 0x3Fu) << 12) |
                      ((uint32_t)((unsigned char)s[*pos + 2] & 0x3Fu) << 6) |
                      ((unsigned char)s[*pos + 3] & 0x3Fu);
        *pos += 4;
        return cp;
    }
    (*pos)++;
    return 0xFFFDu;
}

static int is_emoji(uint32_t cp) {
    if (cp >= 0x1F000u && cp <= 0x1FAFFu) return 1;
    if (cp >= 0x2600u && cp <= 0x27BFu) return 1;
    if (cp == 0xFE0Fu || cp == 0x200Du) return 1;
    return 0;
}

static int is_hard_break(uint32_t cp) {
    return cp == 0x3002u /* 。 */ || cp == 0xFF01u /* ！ */ || cp == 0xFF1Fu /* ？ */ ||
           cp == '!' || cp == '?' || cp == '\n';
}

static int is_soft_break(uint32_t cp) {
    return cp == 0xFF0Cu /* ， */ || cp == 0x3001u /* 、 */ || cp == 0xFF1Bu /* ； */ ||
           cp == 0xFF1Au /* ： */ || cp == ',' || cp == ';' || cp == ':';
}

static int is_speakable(uint32_t cp) {
    if (cp <= 0x20u) return 0;
    if (is_hard_break(cp) || is_soft_break(cp)) return 0;
    if (cp == '.' || cp == 0x201Cu || cp == 0x201Du || cp == 0xFF08u || cp == 0xFF09u ||
        cp == '(' || cp == ')' || cp == '"' || cp == '\'' || cp == '-') {
        return 0;
    }
    return 1;
}

static size_t count_speakable(const char *s, size_t len) {
    size_t pos = 0, n = 0;
    while (pos < len) {
        if (is_speakable(next_cp(s, len, &pos))) ++n;
    }
    return n;
}

/* ---- Local Intent Classifier ---- */
static void normalize_intent(const char *in, cs_buf *out) {
    cs_buf_clear(out);
    if (!in) return;
    size_t len = strlen(in);
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x80u) {
            if (isalnum(c)) cs_buf_putc(out, (char)tolower(c));
            ++i;
            continue;
        }
        if (i + 2 < len) {
            const char *p = in + i;
            if (memcmp(p, "。", 3) == 0 || memcmp(p, "，", 3) == 0 || memcmp(p, "、", 3) == 0 ||
                memcmp(p, "！", 3) == 0 || memcmp(p, "？", 3) == 0 || memcmp(p, "；", 3) == 0 ||
                memcmp(p, "：", 3) == 0 || memcmp(p, "“", 3) == 0 || memcmp(p, "”", 3) == 0 ||
                memcmp(p, "（", 3) == 0 || memcmp(p, "）", 3) == 0 || memcmp(p, "　", 3) == 0) {
                i += 3;
                continue;
            }
        }
        cs_buf_putc(out, in[i]);
        ++i;
    }
}

static int equals_any(const char *s, const char *const *list) {
    for (size_t i = 0; list[i]; ++i) {
        if (strcmp(s, list[i]) == 0) return 1;
    }
    return 0;
}

static int contains_any(const char *s, const char *const *list) {
    for (size_t i = 0; list[i]; ++i) {
        if (strstr(s, list[i]) != NULL) return 1;
    }
    return 0;
}

static size_t count_codepoints(const char *s, size_t len) {
    size_t pos = 0, n = 0;
    while (pos < len) {
        (void)next_cp(s, len, &pos);
        ++n;
    }
    return n;
}

static int is_list_sep(const unsigned char *s, size_t rem, size_t *used) {
    if (rem >= 1 && (s[0] == ',' || s[0] == ';' || s[0] == '\n' || s[0] == '\r')) {
        *used = 1;
        return 1;
    }
    if (rem >= 3 && s[0] == 0xEF && s[1] == 0xBC && s[2] == 0x8C) { /* ， */
        *used = 3;
        return 1;
    }
    if (rem >= 3 && s[0] == 0xE3 && s[1] == 0x80 && s[2] == 0x81) { /* 、 */
        *used = 3;
        return 1;
    }
    return 0;
}

static int matches_goodbye_list(const char *norm_text, const char *list) {
    if (!norm_text || !*norm_text) return 0;
    if (strstr(norm_text, "结束对话") != NULL) return 1;
    if (!list || !*list) return 0;

    const unsigned char *p = (const unsigned char *)list;
    size_t n = strlen(list);
    size_t i = 0;
    cs_buf phrase_norm;
    cs_buf_init(&phrase_norm);
    int matched = 0;

    while (i < n) {
        size_t used = 0;
        while (i < n && (p[i] == ' ' || p[i] == '\t' || is_list_sep(p + i, n - i, &used))) {
            i += used ? used : 1;
            used = 0;
        }
        if (i >= n) break;
        size_t start = i;
        used = 0;
        while (i < n && !is_list_sep(p + i, n - i, &used)) ++i;
        size_t end = i;
        while (end > start && (p[end - 1] == ' ' || p[end - 1] == '\t')) --end;
        if (end <= start) continue;

        char raw[128];
        size_t rlen = end - start;
        if (rlen >= sizeof(raw)) rlen = sizeof(raw) - 1;
        memcpy(raw, p + start, rlen);
        raw[rlen] = '\0';

        normalize_intent(raw, &phrase_norm);
        if (phrase_norm.data && phrase_norm.len > 0 &&
            count_codepoints(phrase_norm.data, phrase_norm.len) >= 2 &&
            strstr(norm_text, phrase_norm.data) != NULL) {
            matched = 1;
            break;
        }
    }

    cs_buf_free(&phrase_norm);
    return matched;
}

cs_intent_kind cs_classify_local_intent(const char *asr_text, const char *goodbye_words) {
    static const char *const kNoise[] = {
        "啊", "嗯", "哦", "呃", "哈", "喂", "欸", "哎", "呀", "噢", "唔", "哼",
        "a", "uh", "um", NULL
    };
    static const char *const kValidSingleChar[] = {
        "好", "是", "对", "行", "不", "没", "有", "要", "来", "换", "停",
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", NULL
    };
    static const char *const kDefaultExit[] = {
        "再见", "拜拜", "退下", "结束对话", NULL
    };
    static const char *const kVolUp[] = {
        "声音大一点", "声音大点", "声音调大", "大声一点", "大声点",
        "音量大一点", "音量调大", "音量加", "加大音量", "调大音量", "调高音量", NULL
    };
    static const char *const kVolDown[] = {
        "声音小一点", "声音小点", "声音调小", "小声一点", "小声点",
        "音量小一点", "音量调小", "音量减", "减小音量", "调小音量", "调低音量", NULL
    };

    cs_buf norm;
    cs_buf_init(&norm);
    normalize_intent(asr_text, &norm);
    const char *s = norm.data ? norm.data : "";
    size_t cp_cnt = count_codepoints(s, norm.len);
    cs_intent_kind kind = CS_INTENT_PASS_THROUGH;

    if (!*s || equals_any(s, kNoise) || (cp_cnt == 1 && !equals_any(s, kValidSingleChar))) {
        kind = CS_INTENT_NOISE;
    } else if ((goodbye_words && *goodbye_words)
                   ? matches_goodbye_list(s, goodbye_words)
                   : contains_any(s, kDefaultExit)) {
        kind = CS_INTENT_EXIT;
    } else if (norm.len <= 27) {
        if (contains_any(s, kVolUp)) kind = CS_INTENT_VOLUME_UP;
        else if (contains_any(s, kVolDown)) kind = CS_INTENT_VOLUME_DOWN;
    }

    cs_buf_free(&norm);
    return kind;
}

/* ---- Text cleaning ---- */
void cs_clean_text(const char *raw, cs_buf *out) {
    cs_buf_clear(out);
    if (!raw || !*raw) return;

    /* Pass 1: strip markdown links [label](url) -> label and bare URLs */
    cs_buf tmp;
    cs_buf_init(&tmp);
    size_t len = strlen(raw);
    for (size_t i = 0; i < len;) {
        if (raw[i] == '[') {
            const char *rb = strstr(raw + i + 1, "](");
            if (rb) {
                const char *rp = strchr(rb + 2, ')');
                if (rp) {
                    cs_buf_append(&tmp, raw + i + 1, (size_t)(rb - (raw + i + 1)));
                    i = (size_t)((rp + 1) - raw);
                    continue;
                }
            }
        }
        if ((len - i >= 7 && memcmp(raw + i, "http://", 7) == 0) ||
            (len - i >= 8 && memcmp(raw + i, "https://", 8) == 0)) {
            while (i < len && !isspace((unsigned char)raw[i]) && raw[i] != ')' && raw[i] != ']') {
                ++i;
            }
            continue;
        }
        cs_buf_putc(&tmp, raw[i]);
        ++i;
    }

    /* Pass 2: strip emoji, markdown tokens, collapse whitespace */
    size_t pos = 0;
    int prev_space = 0;
    const char *src = tmp.data ? tmp.data : "";
    size_t slen = tmp.len;
    while (pos < slen) {
        size_t start = pos;
        uint32_t cp = next_cp(src, slen, &pos);
        if (is_emoji(cp)) continue;
        if (cp == '*' || cp == '#' || cp == '`' || cp == '~' || cp == '>' || cp == '_') continue;
        if (cp == '\r' || cp == '\t' || cp == ' ') {
            if (!prev_space && out->len > 0) {
                cs_buf_putc(out, ' ');
                prev_space = 1;
            }
            continue;
        }
        prev_space = 0;
        cs_buf_append(out, src + start, pos - start);
    }
    cs_buf_free(&tmp);

    /* Trim trailing whitespace */
    while (out->len > 0 && isspace((unsigned char)out->data[out->len - 1])) {
        out->data[--out->len] = '\0';
    }
    /* Trim leading whitespace */
    if (out->len > 0 && isspace((unsigned char)out->data[0])) {
        size_t b = 0;
        while (b < out->len && isspace((unsigned char)out->data[b])) ++b;
        memmove(out->data, out->data + b, out->len - b);
        out->len -= b;
        out->data[out->len] = '\0';
    }
}

void cs_clean_transcript(const char *raw, cs_buf *out) {
    cs_buf_clear(out);
    if (!raw || !*raw) return;
    /* Strip SenseVoiceSmall tags like <|zh|><|NEUTRAL|> */
    cs_buf stripped;
    cs_buf_init(&stripped);
    size_t len = strlen(raw);
    for (size_t i = 0; i < len;) {
        if (i + 1 < len && raw[i] == '<' && raw[i + 1] == '|') {
            const char *end = strstr(raw + i + 2, "|>");
            if (end) {
                i = (size_t)((end + 2) - raw);
                continue;
            }
        }
        cs_buf_putc(&stripped, raw[i]);
        ++i;
    }
    cs_clean_text(stripped.data ? stripped.data : "", out);
    cs_buf_free(&stripped);
}

/* ---- Streaming Sentence Splitter ---- */
void cs_splitter_init(cs_splitter *sp) {
    memset(sp, 0, sizeof(*sp));
    sp->first_min_chars = 6;
    sp->next_min_chars = 12;
    sp->max_clause_chars = 36;
    cs_buf_init(&sp->buf);
}

void cs_splitter_reset(cs_splitter *sp) {
    sp->emitted_count = 0;
    cs_buf_clear(&sp->buf);
}

void cs_splitter_free(cs_splitter *sp) {
    cs_buf_free(&sp->buf);
}

void cs_splitter_feed(cs_splitter *sp, const char *delta, cs_clause_cb cb, void *ctx) {
    if (!sp || !delta || !*delta) return;
    if (cs_buf_puts(&sp->buf, delta) != 0) return;

    size_t pos = 0;
    size_t speakable = 0;
    size_t cut_pos = 0;
    cs_buf cleaned;
    cs_buf_init(&cleaned);

    while (pos < sp->buf.len) {
        uint32_t cp = next_cp(sp->buf.data, sp->buf.len, &pos);
        if (is_speakable(cp)) ++speakable;

        int is_first = (sp->emitted_count == 0);
        int hard = is_hard_break(cp);
        int soft = is_soft_break(cp);
        if (soft && cp == ':' && pos < sp->buf.len) {
            char next_ch = sp->buf.data[pos];
            if (next_ch == '/' || isdigit((unsigned char)next_ch)) soft = 0;
        }

        int should_split = 0;
        if (is_first) {
            if ((hard || soft) && speakable >= sp->first_min_chars) should_split = 1;
            else if (hard && speakable >= 2) should_split = 1;
        } else {
            if (hard && speakable >= sp->next_min_chars) should_split = 1;
            else if (soft && speakable >= sp->max_clause_chars) should_split = 1;
        }
        if (!should_split && speakable >= sp->max_clause_chars + 16) {
            should_split = 1;
        }

        if (should_split) {
            size_t seg_len = pos - cut_pos;
            char *seg = (char *)malloc(seg_len + 1);
            if (seg) {
                memcpy(seg, sp->buf.data + cut_pos, seg_len);
                seg[seg_len] = '\0';
                cs_clean_text(seg, &cleaned);
                free(seg);
                if (cleaned.len > 0 && count_speakable(cleaned.data, cleaned.len) > 0) {
                    sp->emitted_count++;
                    if (cb) cb(cleaned.data, ctx);
                }
            }
            cut_pos = pos;
            speakable = 0;
        }
    }

    cs_buf_free(&cleaned);
    if (cut_pos > 0) {
        size_t rem = sp->buf.len - cut_pos;
        if (rem > 0) memmove(sp->buf.data, sp->buf.data + cut_pos, rem);
        sp->buf.len = rem;
        sp->buf.data[rem] = '\0';
    }
}

void cs_splitter_flush(cs_splitter *sp, cs_clause_cb cb, void *ctx) {
    if (!sp || sp->buf.len == 0) return;
    cs_buf cleaned;
    cs_buf_init(&cleaned);
    cs_clean_text(sp->buf.data, &cleaned);
    cs_buf_clear(&sp->buf);
    if (cleaned.len > 0 && count_speakable(cleaned.data, cleaned.len) > 0) {
        sp->emitted_count++;
        if (cb) cb(cleaned.data, ctx);
    }
    cs_buf_free(&cleaned);
}

/* ---- Streaming WAV header stripper ---- */
static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void cs_wav_stripper_init(cs_wav_stripper *w) {
    memset(w, 0, sizeof(*w));
    w->sample_rate = 24000;
    w->channels = 1;
    w->bits_per_sample = 16;
    cs_buf_init(&w->hdr_buf);
}

void cs_wav_stripper_free(cs_wav_stripper *w) {
    cs_buf_free(&w->hdr_buf);
}

int cs_wav_stripper_feed(cs_wav_stripper *w, const uint8_t *data, size_t len, cs_buf *out_pcm) {
    if (w->error) return -1;
    if (w->header_parsed) {
        return cs_buf_append(out_pcm, data, len);
    }
    if (cs_buf_append(&w->hdr_buf, data, len) != 0) {
        w->error = 1;
        return -1;
    }
    const uint8_t *b = (const uint8_t *)w->hdr_buf.data;
    size_t blen = w->hdr_buf.len;
    if (blen < 12) return 0;
    if (memcmp(b, "RIFF", 4) != 0 || memcmp(b + 8, "WAVE", 4) != 0) {
        w->error = 1;
        return -1;
    }
    size_t off = 12;
    int got_fmt = 0;
    while (off + 8 <= blen) {
        const uint8_t *cid = b + off;
        uint32_t csize = read_le32(b + off + 4);
        off += 8;
        if (memcmp(cid, "fmt ", 4) == 0) {
            if (off + csize > blen) return 0;
            if (csize < 16) { w->error = 1; return -1; }
            uint16_t audio_fmt = read_le16(b + off);
            w->channels = (int)read_le16(b + off + 2);
            w->sample_rate = (int)read_le32(b + off + 4);
            w->bits_per_sample = (int)read_le16(b + off + 14);
            if (audio_fmt != 1 || w->bits_per_sample != 16 ||
                (w->channels != 1 && w->channels != 2) || w->sample_rate < 8000) {
                w->error = 1;
                return -1;
            }
            got_fmt = 1;
            off += csize + (csize & 1u);
        } else if (memcmp(cid, "data", 4) == 0) {
            if (!got_fmt) { w->error = 1; return -1; }
            w->header_parsed = 1;
            if (blen > off) {
                cs_buf_append(out_pcm, b + off, blen - off);
            }
            cs_buf_clear(&w->hdr_buf);
            return 0;
        } else {
            if (off + csize > blen) return 0;
            off += csize + (csize & 1u);
        }
    }
    if (blen > 65536u) {
        w->error = 1;
        return -1;
    }
    return 0;
}

/* ---- Linear resampler to 24kHz mono S16_LE ---- */
void cs_resampler_reset(cs_resampler *r, int src_rate, int src_channels) {
    memset(r, 0, sizeof(*r));
    r->src_rate = src_rate > 0 ? src_rate : 24000;
    r->src_channels = (src_channels == 2) ? 2 : 1;
    r->step = (double)r->src_rate / 24000.0;
}

void cs_resampler_process(cs_resampler *r, const uint8_t *in_pcm, size_t in_len, cs_buf *out_24k) {
    if (!in_pcm || in_len == 0) return;

    /* Align odd byte from previous chunk */
    cs_buf aligned;
    cs_buf_init(&aligned);
    if (r->has_odd_byte) {
        cs_buf_append(&aligned, &r->odd_byte, 1);
        r->has_odd_byte = 0;
    }
    cs_buf_append(&aligned, in_pcm, in_len);
    size_t frame_bytes = (size_t)r->src_channels * 2u;
    size_t rem = aligned.len % frame_bytes;
    if (rem > 0) {
        if (rem == 1) {
            r->odd_byte = (uint8_t)aligned.data[aligned.len - 1];
            r->has_odd_byte = 1;
        }
        aligned.len -= rem;
    }
    if (aligned.len == 0) {
        cs_buf_free(&aligned);
        return;
    }

    size_t nframes = aligned.len / frame_bytes;
    const int16_t *src = (const int16_t *)aligned.data;

    /* Fast path: already 24kHz mono */
    if (r->src_rate == 24000 && r->src_channels == 1) {
        cs_buf_append(out_24k, aligned.data, aligned.len);
        cs_buf_free(&aligned);
        return;
    }

    /* Downmix to mono if stereo */
    int16_t *mono = (int16_t *)malloc(nframes * sizeof(int16_t));
    if (!mono) {
        cs_buf_free(&aligned);
        return;
    }
    if (r->src_channels == 2) {
        for (size_t i = 0; i < nframes; ++i) {
            int32_t avg = ((int32_t)src[2 * i] + (int32_t)src[2 * i + 1]) / 2;
            mono[i] = (int16_t)avg;
        }
    } else {
        memcpy(mono, src, nframes * sizeof(int16_t));
    }

    if (r->src_rate == 24000) {
        cs_buf_append(out_24k, mono, nframes * sizeof(int16_t));
        free(mono);
        cs_buf_free(&aligned);
        return;
    }

    double pos = r->phase;
    while (pos < (double)nframes) {
        int idx = (int)pos;
        double frac = pos - (double)idx;
        int16_t s0 = (idx == 0 && r->has_prev && pos < 0.0) ? r->prev_sample : mono[idx];
        int16_t s1 = (idx + 1 < (int)nframes) ? mono[idx + 1] : mono[nframes - 1];
        if (pos < 0.0 && r->has_prev) {
            frac = pos + 1.0;
            s0 = r->prev_sample;
            s1 = mono[0];
        }
        double v = (double)s0 + ((double)s1 - (double)s0) * frac;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        int16_t out_s = (int16_t)v;
        cs_buf_append(out_24k, &out_s, sizeof(out_s));
        pos += r->step;
    }
    r->phase = pos - (double)nframes;
    r->prev_sample = mono[nframes - 1];
    r->has_prev = 1;

    free(mono);
    cs_buf_free(&aligned);
}
