#define _GNU_SOURCE
#include "cs_audio_mcp.h"

#define XZ_JSON_MAX_TOKENS 4096
#include "../../doubao/src/json.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define GREETING_TEXT_BYTES 241u
#define GREETING_WAV_MAX (128u * 1024u)

/* ---- LX06 Dialog Light API v1 ---- */
int cs_dialog_light(int state) {
    const char *value = getenv("LX06_DIALOG_FD");
    const char *identity = getenv("LX06_DIALOG_CHANNEL");
    if (!value || !identity || state < 0 || state > CS_LIGHT_INTERRUPTED) return -1;
    char *end = NULL;
    long fd = strtol(value, &end, 10);
    if (!end || *end || fd < 3 || fd > 1024) return -1;
    char path[64], actual[96];
    snprintf(path, sizeof(path), "/proc/self/fd/%ld", fd);
    ssize_t n = readlink(path, actual, sizeof(actual) - 1);
    if (n <= 0) return -1;
    actual[n] = '\0';
    if (strncmp(actual, "socket:[", 8) != 0 || strcmp(actual, identity) != 0) return -1;
    unsigned char msg = (unsigned char)state;
    return send((int)fd, &msg, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1 ? 0 : -1;
}

/* ---- Bounded subprocess helper ---- */
static int run_cmd_bounded(char *const argv[], int timeout_ms, cs_buf *out) {
    int pfd[2] = {-1, -1};
    if (out && pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) { close(pfd[0]); close(pfd[1]); }
        return -1;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (!out) dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        if (out) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (out) {
        close(pfd[1]);
        int fl = fcntl(pfd[0], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    }

    int64_t deadline = cs_now_ms() + timeout_ms;
    int status = 0;
    int exited = 0;
    while (1) {
        if (out && pfd[0] >= 0) {
            char tmp[1024];
            ssize_t n = read(pfd[0], tmp, sizeof(tmp));
            if (n > 0) {
                if (out->len < 16384u) {
                    size_t take = (size_t)n;
                    if (out->len + take > 16384u) take = 16384u - out->len;
                    cs_buf_append(out, tmp, take);
                }
            } else if (n == 0) {
                close(pfd[0]);
                pfd[0] = -1;
            }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            exited = 1;
            break;
        }
        if (cs_now_ms() >= deadline) {
            kill(pid, SIGTERM);
            usleep(100000);
            if (waitpid(pid, &status, WNOHANG) == 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
            }
            break;
        }
        if (out && pfd[0] >= 0) {
            struct pollfd p = {pfd[0], POLLIN, 0};
            poll(&p, 1, 25);
        } else {
            usleep(20000);
        }
    }
    if (out && pfd[0] >= 0) {
        char tmp[1024];
        ssize_t n;
        while ((n = read(pfd[0], tmp, sizeof(tmp))) > 0 && out->len < 16384u) {
            size_t take = (size_t)n;
            if (out->len + take > 16384u) take = 16384u - out->len;
            cs_buf_append(out, tmp, take);
        }
        close(pfd[0]);
    }
    if (!exited) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

void cs_mphelper_pause(void) {
    if (access("/usr/bin/mphelper", X_OK) != 0) return;
    char *argv[] = {"/usr/bin/mphelper", "pause", NULL};
    (void)run_cmd_bounded(argv, 1000, NULL);
}

int cs_volume_adjust(int direction) {
    const char *step = direction >= 0 ? "10%+" : "10%-";
    char *argv[] = {"amixer", "-q", "sset", "mysoftvol", (char *)step, NULL};
    return run_cmd_bounded(argv, 1500, NULL);
}

void cs_say_local_notice(const char *text) {
    if (!text || !*text || access("/bin/ubus", X_OK) != 0) return;
    cs_buf payload;
    cs_buf_init(&payload);
    cs_buf_puts(&payload, "{\"text\":");
    cs_buf_append_json_str(&payload, text);
    cs_buf_puts(&payload, ",\"play\":1,\"save\":0}");
    char *argv[] = {"/bin/ubus", "-t", "3", "call", "mibrain", "text_to_speech",
                    payload.data ? payload.data : "{}", NULL};
    (void)run_cmd_bounded(argv, 3500, NULL);
    cs_buf_free(&payload);
}

/* ---- Native greeting.cache playback ---- */
int cs_play_local_greeting(const cs_config *cfg, volatile sig_atomic_t *cancel) {
    if (!cfg->playback_enabled || !cfg->greeting_text[0] || !cfg->script_id[0]) return 0;
    const char *base_dir = getenv("CS_GREETINGS_DIR");
    if (!base_dir || !*base_dir) base_dir = "/data/lx06/greetings";

    char path[512];
    snprintf(path, sizeof(path), "%s/%s/greeting.cache", base_dir, cfg->script_id);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= (off_t)(GREETING_TEXT_BYTES + 44u) ||
        st.st_size > (off_t)(GREETING_TEXT_BYTES + GREETING_WAV_MAX)) {
        close(fd);
        return 0;
    }

    char header_txt[GREETING_TEXT_BYTES];
    if (read(fd, header_txt, GREETING_TEXT_BYTES) != (ssize_t)GREETING_TEXT_BYTES) {
        close(fd);
        return 0;
    }
    header_txt[GREETING_TEXT_BYTES - 1] = '\0';
    if (strcmp(header_txt, cfg->greeting_text) != 0) {
        close(fd);
        return 0;
    }

    size_t wav_len = (size_t)st.st_size - GREETING_TEXT_BYTES;
    unsigned char *wav = (unsigned char *)malloc(wav_len);
    if (!wav) {
        close(fd);
        return 0;
    }
    size_t got = 0;
    while (got < wav_len) {
        ssize_t n = read(fd, wav + got, wav_len - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != wav_len || memcmp(wav, "RIFF", 4) != 0) {
        free(wav);
        return 0;
    }

    const char *aplay_bin = getenv("CS_APLAY_BIN");
    if (!aplay_bin || !*aplay_bin) aplay_bin = "aplay";
    int pfd[2];
    if (pipe(pfd) != 0) {
        free(wav);
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        free(wav);
        return 0;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        close(pfd[1]);
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        execlp(aplay_bin, aplay_bin, "-q", "-D", cfg->alsa_device, "-t", "wav", "-", (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);

    size_t off = 0;
    while (off < wav_len && !(cancel && *cancel)) {
        size_t chunk = wav_len - off;
        if (chunk > 4096u) chunk = 4096u;
        ssize_t n = write(pfd[1], wav + off, chunk);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(pfd[1]);
    free(wav);

    if (cancel && *cancel) {
        kill(pid, SIGTERM);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return 1;
}

/* ---- Continuous 24kHz mono aplay player (async buffered writer) ---- */
#define CS_PLAYER_MAX_QUEUE_BYTES (2u * 1024u * 1024u) /* ~42s @ 24kHz S16_LE */

static void player_clear_queue_locked(cs_player *p) {
    cs_pcm_chunk *c = p->q_head;
    while (c) {
        cs_pcm_chunk *next = c->next;
        free(c);
        c = next;
    }
    p->q_head = p->q_tail = NULL;
    p->q_bytes = 0;
}

void cs_player_init(cs_player *p, const cs_config *cfg) {
    memset(p, 0, sizeof(*p));
    snprintf(p->alsa_device, sizeof(p->alsa_device), "%s",
             cfg->alsa_device[0] ? cfg->alsa_device : "notify");
    p->enabled = cfg->playback_enabled;
    p->tail_mute_ms = cfg->tail_mute_ms;
    p->aplay_fd = -1;
    p->aplay_pid = -1;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
}

void cs_player_set_ref_cb(cs_player *p, cs_player_ref_cb cb, void *ctx) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->ref_cb = cb;
    p->ref_ctx = ctx;
    pthread_mutex_unlock(&p->mu);
}

static void *player_writer_thread(void *arg) {
    cs_player *p = (cs_player *)arg;

    /* Fork aplay inside the writer thread so Linux PR_SET_PDEATHSIG tracks THIS thread
     * (which stays alive through waitpid), NOT the short-lived TTS worker thread. */
    const char *aplay_bin = getenv("CS_APLAY_BIN");
    if (!aplay_bin || !*aplay_bin) aplay_bin = "aplay";
    int pfd[2];
    int aplay_fd = -1;
    pid_t aplay_pid = -1;
    if (pipe(pfd) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            close(pfd[1]);
            dup2(pfd[0], STDIN_FILENO);
            close(pfd[0]);
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                if (dn > 2) close(dn);
            }
            execlp(aplay_bin, aplay_bin, "-q", "-D", p->alsa_device,
                   "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1", "-", (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            close(pfd[0]);
            aplay_fd = pfd[1];
            aplay_pid = pid;
            pthread_mutex_lock(&p->mu);
            p->aplay_pid = pid;
            p->aplay_fd = aplay_fd;
            int already_abort = p->q_abort;
            pthread_mutex_unlock(&p->mu);
            if (already_abort) kill(pid, SIGTERM);
        } else {
            close(pfd[0]);
            close(pfd[1]);
        }
    }

    while (aplay_fd >= 0) {
        pthread_mutex_lock(&p->mu);
        while (!p->q_head && !p->q_eof && !p->q_abort) {
            pthread_cond_wait(&p->cv, &p->mu);
        }
        if (p->q_abort) {
            player_clear_queue_locked(p);
            pthread_mutex_unlock(&p->mu);
            break;
        }
        cs_pcm_chunk *c = p->q_head;
        if (!c) {
            /* q_eof == 1 and queue empty */
            pthread_mutex_unlock(&p->mu);
            break;
        }
        p->q_head = c->next;
        if (!p->q_head) p->q_tail = NULL;
        p->q_bytes -= c->len;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);

        size_t off = 0;
        int write_err = 0;
        while (off < c->len) {
            pthread_mutex_lock(&p->mu);
            int aborted = p->q_abort;
            pthread_mutex_unlock(&p->mu);
            if (aborted) break;
            size_t step = c->len - off;
            if (step > 4096u) step = 4096u;
            ssize_t n = write(aplay_fd, c->data + off, step);
            if (n > 0) {
                pthread_mutex_lock(&p->mu);
                cs_player_ref_cb rcb = p->ref_cb;
                void *rctx = p->ref_ctx;
                pthread_mutex_unlock(&p->mu);
                if (rcb) rcb(c->data + off, (size_t)n, 24000u, rctx);
                off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                write_err = 1;
                break;
            }
        }
        if (off > 0) {
            pthread_mutex_lock(&p->mu);
            p->bytes_written += off;
            pthread_mutex_unlock(&p->mu);
        }
        free(c);
        if (write_err) break;
    }

    pthread_mutex_lock(&p->mu);
    player_clear_queue_locked(p);
    p->aplay_fd = -1;
    int kill_fast = p->q_abort;
    pthread_mutex_unlock(&p->mu);

    if (aplay_fd >= 0) close(aplay_fd);
    if (aplay_pid > 0) {
        if (kill_fast) kill(aplay_pid, SIGTERM);
        int status = 0;
        while (waitpid(aplay_pid, &status, 0) < 0 && errno == EINTR) {
            pthread_mutex_lock(&p->mu);
            int ab = p->q_abort;
            pthread_mutex_unlock(&p->mu);
            if (ab) kill(aplay_pid, SIGTERM);
        }
    }

    pthread_mutex_lock(&p->mu);
    p->aplay_pid = -1;
    if (p->playing) {
        p->playing = 0;
        if (!p->q_abort && p->tail_mute_ms > 0) {
            p->tail_mute_until_ms = cs_now_ms() + p->tail_mute_ms;
        }
    }
    p->th_done = 1;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

void cs_player_destroy(cs_player *p) {
    if (!p) return;
    cs_player_interrupt(p);
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
}

static int player_ensure_open_locked(cs_player *p) {
    if (p->th_started && !p->th_done) return 0;
    if (p->th_started && p->th_done) {
        pthread_t old_th = p->th;
        p->th_started = 0;
        p->th_done = 0;
        pthread_mutex_unlock(&p->mu);
        pthread_join(old_th, NULL);
        pthread_mutex_lock(&p->mu);
        if (p->th_started && !p->th_done) return 0;
    }

    p->aplay_pid = -1;
    p->aplay_fd = -1;
    p->playing = 1;
    p->bytes_written = 0;
    p->q_eof = 0;
    p->q_abort = 0;
    p->th_done = 0;
    if (pthread_create(&p->th, NULL, player_writer_thread, p) != 0) {
        p->playing = 0;
        return -1;
    }
    p->th_started = 1;
    return 0;
}

int cs_player_write_pcm(cs_player *p, const uint8_t *pcm, size_t len) {
    if (!p || !pcm || len == 0) return 0;
    if (!p->enabled) return 0;

    cs_pcm_chunk *chunk = (cs_pcm_chunk *)malloc(sizeof(cs_pcm_chunk) + len);
    if (!chunk) return -1;
    chunk->next = NULL;
    chunk->len = len;
    memcpy(chunk->data, pcm, len);

    pthread_mutex_lock(&p->mu);
    if (player_ensure_open_locked(p) != 0) {
        pthread_mutex_unlock(&p->mu);
        free(chunk);
        return -1;
    }
    while (!p->q_abort && !p->th_done && p->q_bytes >= CS_PLAYER_MAX_QUEUE_BYTES) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&p->cv, &p->mu, &ts);
    }
    if (p->q_abort || p->th_done) {
        pthread_mutex_unlock(&p->mu);
        free(chunk);
        return -1;
    }
    if (p->q_tail) {
        p->q_tail->next = chunk;
    } else {
        p->q_head = chunk;
    }
    p->q_tail = chunk;
    p->q_bytes += len;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    return 0;
}

void cs_player_drain(cs_player *p, volatile sig_atomic_t *cancel) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    if (!p->th_started) {
        pthread_mutex_unlock(&p->mu);
        return;
    }
    p->q_eof = 1;
    pthread_cond_broadcast(&p->cv);
    while (!p->th_done) {
        if (cancel && *cancel) {
            p->q_abort = 1;
            player_clear_queue_locked(p);
            if (p->aplay_pid > 0) kill(p->aplay_pid, SIGTERM);
            pthread_cond_broadcast(&p->cv);
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 30 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&p->cv, &p->mu, &ts);
    }
    pthread_t th = p->th;
    p->th_started = 0;
    pthread_mutex_unlock(&p->mu);
    pthread_join(th, NULL);
}

void cs_player_interrupt(cs_player *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->q_abort = 1;
    p->q_eof = 1;
    player_clear_queue_locked(p);
    if (p->aplay_pid > 0) kill(p->aplay_pid, SIGTERM);
    p->tail_mute_until_ms = 0;
    pthread_cond_broadcast(&p->cv);
    int join = p->th_started;
    pthread_t th = p->th;
    p->th_started = 0;
    pthread_mutex_unlock(&p->mu);
    if (join) pthread_join(th, NULL);
}

int cs_player_is_playing(cs_player *p) {
    if (!p) return 0;
    pthread_mutex_lock(&p->mu);
    int pl = p->playing;
    pthread_mutex_unlock(&p->mu);
    return pl;
}

int cs_player_is_muted(cs_player *p) {
    if (!p) return 0;
    pthread_mutex_lock(&p->mu);
    int m = p->playing || (p->tail_mute_until_ms > 0 && cs_now_ms() < p->tail_mute_until_ms);
    pthread_mutex_unlock(&p->mu);
    return m;
}

/* ---- Mic FIFO reader (16kHz mono S16_LE + linear gain) ---- */
static double db_to_linear(double db) {
    /* 10^(db/20) using exp approximation (no -lm required). */
    if (db == 0.0) return 1.0;
    if (db < -24.0) db = -24.0;
    if (db > 24.0) db = 24.0;
    double x = db * (2.3025850929940459 / 20.0);
    double term = 1.0, sum = 1.0;
    for (int k = 1; k <= 14; ++k) {
        term *= x / (double)k;
        sum += term;
    }
    return sum;
}

int cs_mic_open(cs_mic *m, const cs_config *cfg, int timeout_ms, volatile sig_atomic_t *cancel) {
    memset(m, 0, sizeof(*m));
    m->fd = -1;
    m->gain_linear = db_to_linear(cfg->input_gain_db);
    if (!cfg->mic_fifo[0]) return -1;

    int64_t deadline = cs_now_ms() + timeout_ms;
    while (!(cancel && *cancel)) {
        int fd = open(cfg->mic_fifo, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            m->fd = fd;
            return 0;
        }
        if (cs_now_ms() >= deadline) break;
        usleep(30000);
    }
    return -1;
}

int cs_mic_read(cs_mic *m, int16_t *out, size_t max_samples, int timeout_ms, volatile sig_atomic_t *cancel) {
    if (!m || m->fd < 0 || !out || max_samples == 0) return -1;
    size_t want_bytes = max_samples * 2u;
    size_t got = 0;
    uint8_t *dst = (uint8_t *)out;
    int64_t deadline = cs_now_ms() + timeout_ms;

    while (got < want_bytes) {
        if (cancel && *cancel) return 0;
        ssize_t n = read(m->fd, dst + got, want_bytes - got);
        if (n > 0) {
            got += (size_t)n;
            if (got >= 320u && (got % 2u) == 0) break; /* return >= 10ms chunk promptly */
            continue;
        }
        if (n == 0) {
            return (got >= 2u) ? (int)(got / 2u) : -1;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int64_t left = deadline - cs_now_ms();
            if (left <= 0) return (int)(got / 2u);
            struct pollfd p = {m->fd, POLLIN, 0};
            poll(&p, 1, left > 40 ? 40 : (int)left);
            continue;
        }
        return -1;
    }

    size_t nsamples = got / 2u;
    if (m->gain_linear != 1.0) {
        for (size_t i = 0; i < nsamples; ++i) {
            double v = (double)out[i] * m->gain_linear;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            out[i] = (int16_t)v;
        }
    }
    return (int)nsamples;
}

void cs_mic_close(cs_mic *m) {
    if (!m) return;
    if (m->fd >= 0) {
        close(m->fd);
        m->fd = -1;
    }
}

/* ---- Dynamic LX06 MCP Discovery & Execution ---- */
static void sanitize_openai_name(const char *tool, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; tool[i] && j + 1 < cap; ++i) {
        unsigned char c = (unsigned char)tool[i];
        out[j++] = (isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    }
    out[j] = '\0';
}

static int valid_script_name(const char *s) {
    if (!s || !*s || strlen(s) > 64) return 0;
    if (strstr(s, "..") || strchr(s, '/')) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (!(isalnum(*p) || *p == '.' || *p == '_' || *p == '-')) return 0;
    }
    return 1;
}

static void inspect_mcp_script(cs_mcp_registry *reg, const char *apps_dir, const char *script) {
    if (reg->count >= CS_MAX_MCP || !valid_script_name(script)) return;
    for (int i = 0; i < reg->count; ++i) {
        if (strcmp(reg->entries[i].script, script) == 0) return;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/%s", apps_dir, script);
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return;

    FILE *f = fopen(path, "r");
    if (!f) return;

    cs_mcp_entry e;
    memset(&e, 0, sizeof(e));
    snprintf(e.script, sizeof(e.script), "%s", script);
    snprintf(e.path, sizeof(e.path), "%s", path);

    char line[512];
    int lines = 0;
    while (lines < 64 && fgets(line, sizeof(line), f)) {
        lines++;
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (strcmp(line, "# LX06-HOME-MCP: 1") == 0) {
            e.kind = CS_MCP_HOME;
            snprintf(e.tool_name, sizeof(e.tool_name), "mijia_control");
            snprintf(e.openai_name, sizeof(e.openai_name), "mijia_control");
        } else if (strcmp(line, "# LX06-MUSIC-MCP: 1") == 0) {
            e.kind = CS_MCP_MUSIC;
            snprintf(e.tool_name, sizeof(e.tool_name), "music_control");
            snprintf(e.openai_name, sizeof(e.openai_name), "music_control");
        } else if (strncmp(line, "# LX06-MCP-TOOL: ", 17) == 0) {
            e.kind = CS_MCP_GENERIC;
            snprintf(e.tool_name, sizeof(e.tool_name), "%.*s", (int)(sizeof(e.tool_name) - 1), line + 17);
            sanitize_openai_name(e.tool_name, e.openai_name, sizeof(e.openai_name));
        } else if (strncmp(line, "# LX06-MCP-DESCRIPTION: ", 24) == 0) {
            snprintf(e.description, sizeof(e.description), "%.*s", (int)(sizeof(e.description) - 1), line + 24);
        } else if (strncmp(line, "# LX06-MCP-DESC: ", 17) == 0) {
            if (!e.description[0]) {
                snprintf(e.description, sizeof(e.description), "%.*s", (int)(sizeof(e.description) - 1), line + 17);
            }
        } else if (strncmp(line, "# LX06-MCP-XIAOAI-REPLY: ", 25) == 0) {
            if (strcmp(line + 25, "native") == 0) e.xiaoai_reply_native = 1;
        } else if (strcmp(line, "# LX06-MUSIC-MCP-SKIP-TITLE: 1") == 0) {
            e.music_skip_title = 1;
        } else if (strncmp(line, "# LX06-MCP-CHANNEL-WORDS: ", 26) == 0 ||
                   strncmp(line, "# 小爱通道唤醒词=", 22) == 0) {
            e.has_channel_words = 1;
        }
    }
    fclose(f);

    if (e.kind == 0) return;
    if (e.kind == CS_MCP_HOME) reg->has_home = 1;
    if (e.kind == CS_MCP_MUSIC) reg->has_music = 1;
    reg->entries[reg->count++] = e;
}

void cs_mcp_discover(cs_mcp_registry *reg, const cs_config *cfg) {
    memset(reg, 0, sizeof(*reg));
    if (!cfg->apps_dir[0] || !cfg->mcp_scripts[0]) return;

    /* Wrap JSON array in an object so xz_json_parse accepts it */
    cs_buf wrapped;
    cs_buf_init(&wrapped);
    cs_buf_printf(&wrapped, "{\"rows\":%s}", cfg->mcp_scripts);
    xz_json_doc *doc = (xz_json_doc *)calloc(1, sizeof(*doc));
    if (doc && wrapped.data && xz_json_parse(doc, wrapped.data, wrapped.len) == 0) {
        int rows = xz_json_object_get(doc, 0, "rows");
        if (rows >= 0 && doc->tokens[rows].type == XZ_JSON_ARRAY) {
            for (int r = doc->tokens[rows].first_child; r >= 0; r = doc->tokens[r].next_sibling) {
                if (doc->tokens[r].type != XZ_JSON_OBJECT) continue;
                char sname[80];
                int fields = xz_json_object_get(doc, r, "fields");
                if (fields >= 0 && doc->tokens[fields].type == XZ_JSON_OBJECT) {
                    if (xz_json_get_string(doc, fields, "script", sname, sizeof(sname)) == 0) {
                        inspect_mcp_script(reg, cfg->apps_dir, sname);
                    }
                } else if (xz_json_get_string(doc, r, "script", sname, sizeof(sname)) == 0) {
                    inspect_mcp_script(reg, cfg->apps_dir, sname);
                }
            }
        }
    }
    free(doc);
    cs_buf_free(&wrapped);
}

static int run_mcp_subprocess(const cs_mcp_entry *e,
                              const char *const argv[],
                              const char *const extra_env[],
                              int timeout_ms,
                              cs_buf *stdout_out) {
    int out_p[2] = {-1, -1};
    if (pipe(out_p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]);
        close(out_p[1]);
        return -1;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        close(out_p[0]);
        dup2(out_p[1], STDOUT_FILENO);
        close(out_p[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        setenv("LX06_MCP_SESSION", "1", 1);
        setenv("LX06_MCP_XIAOAI_REPLY", e->xiaoai_reply_native ? "1" : "0", 1);
        if (extra_env) {
            for (size_t i = 0; extra_env[i]; ++i) {
                const char *eq = strchr(extra_env[i], '=');
                if (eq && eq > extra_env[i]) {
                    char k[64];
                    size_t kl = (size_t)(eq - extra_env[i]);
                    if (kl < sizeof(k)) {
                        memcpy(k, extra_env[i], kl);
                        k[kl] = '\0';
                        setenv(k, eq + 1, 1);
                    }
                }
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }

    close(out_p[1]);
    int fl = fcntl(out_p[0], F_GETFL, 0);
    if (fl >= 0) fcntl(out_p[0], F_SETFL, fl | O_NONBLOCK);

    int64_t deadline = cs_now_ms() + timeout_ms;
    int status = 0;
    int exited = 0;
    while (1) {
        char tmp[1024];
        ssize_t n = read(out_p[0], tmp, sizeof(tmp));
        if (n > 0 && stdout_out->len < 16384u) {
            size_t take = (size_t)n;
            if (stdout_out->len + take > 16384u) take = 16384u - stdout_out->len;
            cs_buf_append(stdout_out, tmp, take);
        }
        if (waitpid(pid, &status, WNOHANG) == pid) {
            exited = 1;
            break;
        }
        if (cs_now_ms() >= deadline) {
            kill(pid, SIGTERM);
            usleep(100000);
            if (waitpid(pid, &status, WNOHANG) == 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
            }
            break;
        }
        struct pollfd p = {out_p[0], POLLIN, 0};
        poll(&p, 1, 25);
    }
    char tmp[1024];
    ssize_t n;
    while ((n = read(out_p[0], tmp, sizeof(tmp))) > 0 && stdout_out->len < 16384u) {
        size_t take = (size_t)n;
        if (stdout_out->len + take > 16384u) take = 16384u - stdout_out->len;
        cs_buf_append(stdout_out, tmp, take);
    }
    close(out_p[0]);
    return (exited && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void format_mcp_output(const char *tool_name, const char *raw_stdout,
                              cs_buf *out, int *end_dialog_out) {
    cs_buf_clear(out);
    if (end_dialog_out) *end_dialog_out = 0;

    if (!raw_stdout || !*raw_stdout) {
        cs_buf_puts(out, "操作已完成。");
        return;
    }

    /* Try to parse last JSON line from stdout */
    const char *json_start = strrchr(raw_stdout, '{');
    xz_json_doc *doc = (xz_json_doc *)calloc(1, sizeof(*doc));
    if (doc && json_start && xz_json_parse(doc, json_start, strlen(json_start)) == 0) {
        int ed = xz_json_object_get(doc, 0, "end_dialog");
        if (ed >= 0 && doc->tokens[ed].type == XZ_JSON_PRIMITIVE) {
            size_t el = doc->tokens[ed].end - doc->tokens[ed].start;
            if (el == 4 && memcmp(json_start + doc->tokens[ed].start, "true", 4) == 0) {
                if (end_dialog_out) *end_dialog_out = 1;
            }
        }
        /* Use heap buffers so large search/evidence payloads (up to 4KB)
         * are not truncated to 1KB speech-sized snippets before reaching the LLM. */
        size_t bcap = 4096u;
        char *smsg = (char *)malloc(bcap);
        char *qmsg = (char *)malloc(bcap);
        char *msg = (char *)malloc(bcap);
        char *err = (char *)malloc(1024u);
        int has_s = (smsg && xz_json_get_string(doc, 0, "speech_message", smsg, bcap) == 0 && smsg[0]);
        int has_q = (qmsg && xz_json_get_string(doc, 0, "query_message", qmsg, bcap) == 0 && qmsg[0]);
        int has_m = (msg && xz_json_get_string(doc, 0, "message", msg, bcap) == 0 && msg[0]);
        int has_e = (err && xz_json_get_string(doc, 0, "error", err, 1024u) == 0 && err[0]);
        const char *text = has_s ? smsg : (has_q ? qmsg : (has_m ? msg : (has_e ? err : "")));

        if (strcmp(tool_name, "mijia_control") == 0 && text[0] &&
            strstr(text, "操作指令已受理") != NULL) {
            cs_buf_puts(out, "智能家居指令已下发执行。");
        } else if (text[0]) {
            cs_buf_puts(out, text);
            int is_media = (strcmp(tool_name, "music_control") == 0 ||
                            strstr(tool_name, "story") != NULL);
            if (is_media && strstr(text, "播放《") != NULL) {
                cs_buf_puts(out, "（音频即将开始播放，请用极简短的一句话确认即可）");
            }
        } else {
            cs_buf_puts(out, raw_stdout);
        }
        free(smsg);
        free(qmsg);
        free(msg);
        free(err);
    } else {
        cs_buf_puts(out, raw_stdout);
    }
    free(doc);
}

static int exec_mcp_argv(const cs_mcp_entry *e,
                         const char *const sh_args[], size_t sh_argc,
                         const char *const extra_env[],
                         int timeout_ms, cs_buf *out) {
    const char *settings = getenv("CS_SETTINGS_BIN");
    if (!settings || !*settings) settings = "/usr/lib/lx06/script-settings";
    int use_settings = (access(settings, X_OK) == 0);

    const char *argv[16];
    size_t n = 0;
    if (use_settings) {
        argv[n++] = settings;
        argv[n++] = "run";
        argv[n++] = e->path;
    }
    argv[n++] = "/bin/sh";
    argv[n++] = e->path;
    for (size_t i = 0; i < sh_argc && n + 1 < 16; ++i) {
        argv[n++] = sh_args[i];
    }
    argv[n] = NULL;
    return run_mcp_subprocess(e, argv, extra_env, timeout_ms, out);
}

int cs_mcp_execute(const cs_mcp_registry *reg,
                   const cs_config *cfg,
                   const char *openai_name,
                   const char *args_json,
                   cs_buf *result_out,
                   int *end_dialog_out) {
    (void)cfg;
    cs_buf_clear(result_out);
    if (end_dialog_out) *end_dialog_out = 0;

    xz_json_doc *adoc = (xz_json_doc *)calloc(1, sizeof(*adoc));
    int has_args = (adoc && args_json && *args_json &&
                    xz_json_parse(adoc, args_json, strlen(args_json)) == 0);

    if (strcmp(openai_name, "volume_control") == 0) {
        char op[32] = "adjust", val[32] = "";
        int dir = 1;
        if (has_args) {
            (void)xz_json_get_string(adoc, 0, "operation", op, sizeof(op));
            if (xz_json_get_string(adoc, 0, "direction", val, sizeof(val)) == 0) {
                if (strcmp(val, "down") == 0) dir = -1;
            }
        }
        /* Prefer mijia_mcp.sh --home-mcp-volume if present, fallback to amixer */
        const cs_mcp_entry *home = NULL;
        for (int i = 0; i < reg->count; ++i) {
            if (reg->entries[i].kind == CS_MCP_HOME) { home = &reg->entries[i]; break; }
        }
        int rc = -1;
        if (home) {
            char step_s[16];
            if (strcmp(op, "adjust") == 0) {
                snprintf(step_s, sizeof(step_s), "%d", dir > 0 ? 15 : -15);
            } else {
                step_s[0] = '\0';
                if (has_args) (void)xz_json_get_string(adoc, 0, "value", step_s, sizeof(step_s));
            }
            const char *sargs[] = {"--home-mcp-volume", op, step_s};
            cs_buf raw;
            cs_buf_init(&raw);
            rc = exec_mcp_argv(home, sargs, 3, NULL, 8000, &raw);
            format_mcp_output("volume_control", raw.data ? raw.data : "", result_out, end_dialog_out);
            cs_buf_free(&raw);
        } else {
            rc = cs_volume_adjust(dir);
            cs_buf_puts(result_out, rc == 0 ? (dir > 0 ? "音量已调大。" : "音量已调小。")
                                            : "调节音量失败。");
        }
        free(adoc);
        return rc;
    }

    const cs_mcp_entry *found = NULL;
    for (int i = 0; i < reg->count; ++i) {
        if (strcmp(reg->entries[i].openai_name, openai_name) == 0 ||
            strcmp(reg->entries[i].tool_name, openai_name) == 0) {
            found = &reg->entries[i];
            break;
        }
    }
    if (!found) {
        free(adoc);
        cs_buf_printf(result_out, "未找到本机 MCP 工具：%s", openai_name);
        return -1;
    }

    cs_buf raw;
    cs_buf_init(&raw);
    int rc = -1;

    if (found->kind == CS_MCP_HOME) {
        char action[64] = "native", device[128] = "当前房间", cmd[256] = "", utt[256] = "";
        if (has_args) {
            (void)xz_json_get_string(adoc, 0, "action", action, sizeof(action));
            (void)xz_json_get_string(adoc, 0, "device", device, sizeof(device));
            if (xz_json_get_string(adoc, 0, "value", cmd, sizeof(cmd)) != 0 || !cmd[0]) {
                (void)xz_json_get_string(adoc, 0, "command", cmd, sizeof(cmd));
            }
            (void)xz_json_get_string(adoc, 0, "utterance", utt, sizeof(utt));
        }
        if (!action[0]) snprintf(action, sizeof(action), "native");
        if (!device[0]) snprintf(device, sizeof(device), "当前房间");
        if (!utt[0] && cmd[0]) snprintf(utt, sizeof(utt), "%s", cmd);
        if (strcmp(action, "native") == 0 && !cmd[0] && utt[0]) snprintf(cmd, sizeof(cmd), "%s", utt);
        const char *sargs[] = {"--home-mcp-action", action, device, cmd, utt};
        rc = exec_mcp_argv(found, sargs, 5, NULL, 15000, &raw);
    } else if (found->kind == CS_MCP_MUSIC) {
        char action[32] = "play", query[256] = "";
        if (has_args) {
            (void)xz_json_get_string(adoc, 0, "action", action, sizeof(action));
            (void)xz_json_get_string(adoc, 0, "query", query, sizeof(query));
        }
        if (!action[0]) snprintf(action, sizeof(action), "play");
        int timeout_ms = 12000;
        if (strcmp(action, "play") == 0) timeout_ms = 36000;
        else if (strcmp(action, "next") == 0 || strcmp(action, "previous") == 0 ||
                 strcmp(action, "replay") == 0) timeout_ms = 22000;
        int skip_title = found->music_skip_title &&
                         (strcmp(action, "next") == 0 || strcmp(action, "previous") == 0);
        const char *menv[] = {
            "LX06_MCP_MUSIC_FINAL=1",
            skip_title ? "LX06_MCP_SKIP_TITLE=1" : "LX06_MCP_SKIP_TITLE=0",
            NULL
        };
        const char *sargs[] = {"--music-mcp", action, query};
        rc = exec_mcp_argv(found, sargs, 3, menv, timeout_ms, &raw);
    } else {
        char utt[256] = "", query[256] = "";
        if (has_args) {
            (void)xz_json_get_string(adoc, 0, "utterance", utt, sizeof(utt));
            (void)xz_json_get_string(adoc, 0, "query", query, sizeof(query));
        }
        /* Match guard for self.task.run when script defines channel words */
        if (strcmp(found->tool_name, "self.task.run") == 0 && found->has_channel_words && utt[0]) {
            cs_buf mout;
            cs_buf_init(&mout);
            const char *margs[] = {"--mcp-match", utt};
            int mrc = exec_mcp_argv(found, margs, 2, NULL, 3000, &mout);
            int matched = (mrc == 0 && mout.data && strcmp(mout.data, "match\n") == 0);
            cs_buf_free(&mout);
            if (!matched) {
                free(adoc);
                cs_buf_free(&raw);
                cs_buf_puts(result_out, "本轮原话未匹配本机 MCP 通道词。");
                return -1;
            }
        }
        int is_story = (strcmp(found->tool_name, "self.story.playback") == 0);
        int timeout_ms = is_story ? 36000 : 18000;
        const char *genv[] = {is_story ? "LX06_MCP_MUSIC_FINAL=1" : NULL, NULL};

        if (strcmp(found->tool_name, "self.news.search") == 0 && (query[0] || utt[0])) {
            /* Prefer LLM-planned query over auto-injected ASR utterance so
             * ASR typo correction and multi-round query reformulation take effect. */
            const char *qarg = query[0] ? query : utt;
            const char *sargs[] = {"--mcp-tool", "self.news.search", qarg};
            rc = exec_mcp_argv(found, sargs, 3, genv, timeout_ms, &raw);
        } else {
            const char *ajson = (args_json && *args_json) ? args_json : "{}";
            const char *sargs[] = {"--mcp-tool", ajson};
            rc = exec_mcp_argv(found, sargs, 2, genv, timeout_ms, &raw);
        }
    }

    free(adoc);
    format_mcp_output(found->openai_name, raw.data ? raw.data : "", result_out, end_dialog_out);
    cs_buf_free(&raw);
    return rc;
}
