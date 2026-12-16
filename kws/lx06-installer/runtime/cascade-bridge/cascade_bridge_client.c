/* LX06 WebAdmin (rc123/rc134) Cascade Bridge Client
 * Zero external dependencies (POSIX C99 + pthreads only, no -lm).
 * Connects WebAdmin session-run + processed-mic-read + lx06-dialog-light +
 * native greeting.cache + dynamic MCP plugins (mijia/music/story/news/weather/time/custom)
 * to AX5 xiaoai_cascade_server over 0xA55A TCP.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* ---- 0xA55A Bridge Protocol (matches xiaoai-plus/src/bridge/protocol.hpp) ---- */
#define MAGIC0 0xA5
#define MAGIC1 0x5A
#define PROTO_VER 1
#define MAX_PAYLOAD_BYTES (256u * 1024u)
#define DEFAULT_CREDITS_BYTES 73728u
#define MAX_CONCURRENT_RPC 4

#define FLAG_NOTIFY 0x01
#define FLAG_REF_PLAYING 0x02
#define FLAG_EXTERNAL_WAKE 0x04

/* Native WebAdmin greeting.cache layout (matches runtime/common/script-greeting.h) */
#define GREETING_TEXT_BYTES 241u
#define GREETING_WAV_MAX (128u * 1024u)
#define GREETING_FILE "greeting.cache"

enum {
    FT_HELLO = 0x01,
    FT_HELLO_ACK = 0x02,
    FT_AUDIO_UP = 0x10,
    FT_AUDIO_DOWN = 0x11,
    FT_AUDIO_INTERRUPT = 0x12,
    FT_AUDIO_DRAIN = 0x13,
    FT_CHUNK_ACK = 0x14,
    FT_DRAIN_ACK = 0x15,
    FT_SESSION_END = 0x16,
    FT_LED_CMD = 0x20,
    FT_MPHELPER_PAUSE = 0x21,
    FT_VOLUME_CMD = 0x22,
    FT_SAY_REPEAT = 0x23,
    FT_VOLUME_ACK = 0x24,
    FT_SAY_REPEAT_ACK = 0x25,
    FT_DIALOG_LOG = 0x26,
    FT_NATIVE_WAKE = 0x30,
    FT_KEY_EVENT = 0x31,
    FT_LOCAL_RPC_REQ = 0x32,
    FT_LOCAL_RPC_RESP = 0x33,
    FT_WAKE_BARGE_IN = 0x34,
    FT_PING = 0x40,
    FT_PONG = 0x41,
};

enum {
    LED_OP_OFF = 0,
    LED_OP_LISTEN = 1,
    LED_OP_THINK = 2,
    LED_OP_SPEAK = 3,
    LED_OP_NATIVE_TAKEOVER = 4,
};

enum {
    RF_OK = 1,
    RF_TIMEOUT = 0,
    RF_FATAL = -1,
};

typedef struct {
    uint8_t magic[2];
    uint8_t type;
    uint8_t flags;
    uint32_t generation;
    uint32_t seq;
    uint32_t trigger_seq;
    uint32_t payload_len;
} FrameHeader;

typedef struct {
    uint16_t version;
    uint16_t up_channels;
    uint32_t up_sample_rate;
    uint32_t down_sample_rate;
    uint32_t init_credits_bytes;
    int32_t s32_shift;
    int32_t input_channel;
    char token[64];
} HelloPayload;

typedef struct {
    uint8_t accepted;
    uint8_t reserved[3];
    int32_t s32_shift;
    int32_t input_channel;
    int32_t stop_key_code;
    char stop_key_device[64];
} HelloAckPayload;

typedef struct {
    uint64_t capture_generation;
    uint64_t first_sample;
} AudioUpMeta;

typedef struct {
    uint8_t result;
    uint8_t reserved[3];
    uint32_t freed_bytes;
} ChunkAckPayload;

_Static_assert(sizeof(FrameHeader) == 20, "FrameHeader must be 20 bytes");
_Static_assert(sizeof(HelloPayload) == 88, "HelloPayload must be 88 bytes");
_Static_assert(sizeof(HelloAckPayload) == 80, "HelloAckPayload must be 80 bytes");
_Static_assert(sizeof(AudioUpMeta) == 16, "AudioUpMeta must be 16 bytes");
_Static_assert(sizeof(ChunkAckPayload) == 8, "ChunkAckPayload must be 8 bytes");

/* ---- Web88 semantic dialog logging (aligned with doubao_watch.sh / xz_watch.sh) ---- */
static void bridge_dialog_log(const char *tag, const char *text) {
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

/* ---- LX06 Dialog Light API v1 (non-blocking 1-byte send on LX06_DIALOG_FD) ---- */
enum {
    LX06_LIGHT_END = 0,
    LX06_LIGHT_WAKE = 1,
    LX06_LIGHT_LISTENING = 2,
    LX06_LIGHT_THINKING = 3,
    LX06_LIGHT_SPEAKING = 4,
    LX06_LIGHT_INTERRUPTED = 5,
    LX06_LIGHT_COUNT = 6,
};

static int lx06_dialog_light(int state) {
    const char *value = getenv("LX06_DIALOG_FD");
    const char *identity = getenv("LX06_DIALOG_CHANNEL");
    if (!value || !identity || state < 0 || state >= LX06_LIGHT_COUNT) return -1;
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

/* ---- Dynamic MCP Registry (WebAdmin rc134 contract) ---- */
enum {
    MCP_KIND_NONE = 0,
    MCP_KIND_HOME = 1,
    MCP_KIND_MUSIC = 2,
    MCP_KIND_GENERIC = 3,
};

#define MAX_MCP_ENTRIES 16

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
} McpEntry;

/* ---- Global state ---- */
static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_barge_in = 0;
static int g_sock = -1;
static int g_max_fd = 1024;
static pthread_mutex_t g_tx_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_up_seq = 0;

static const char *g_aplay_bin = "aplay";
static const char *g_alsa_device = "notify";
static const char *g_apps_dir = "/data/lx06/apps";
static const char *g_mijia_script = "/data/lx06/apps/mijia_mcp.sh";
static const char *g_music_script = "/data/lx06/apps/online_music_mcp.sh";
static const char *g_ubus_bin = "/bin/ubus";
static const char *g_greeting_dir = "/data/lx06/greetings";

static int g_playback_enabled = 1;
static int g_tail_mute_ms = 300;
static int g_connect_timeout_ms = 3000;
static int g_idle_seconds = 120;
static int32_t g_input_gain_q12 = 4096; /* Q12 fixed-point gain (4096 = 0.00 dB) */
static const char *g_builtin_tools_policy = "auto";

static McpEntry g_mcp_entries[MAX_MCP_ENTRIES];
static int g_mcp_count = 0;
static int g_mcp_explicit = 0;

/* Local cached greeting state */
static uint8_t *g_greeting_pcm = NULL;
static size_t g_greeting_len = 0;
static unsigned g_greeting_rate = 16000;
static unsigned g_greeting_channels = 1;
static int g_greeting_duration_ms = 0;

static void handle_stop_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void handle_barge_sig(int sig) {
    (void)sig;
    g_barge_in = 1;
}

static void install_signal(int sig, void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Disable SA_RESTART so blocking syscalls wake promptly. */
    (void)sigaction(sig, &sa, NULL);
}

static void reset_child_signals(void) {
    signal(SIGPIPE, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

static void close_nonstd_fds(void) {
    for (int fd = 3; fd < g_max_fd; ++fd) {
        close(fd);
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* Convert dB in [-12.0, +12.0] to Q12 fixed-point linear multiplier without -lm. */
static int32_t db_to_q12(const char *s) {
    /* 10^(d/20) * 4096 for d = -12..+12 */
    static const int32_t kLut[25] = {
        1029, 1154, 1295, 1453, 1631, 1830, 2053, 2303, 2584, 2900, 3254, 3651,
        4096,
        4596, 5157, 5786, 6492, 7284, 8173, 9170, 10289, 11544, 12953, 14533, 16306
    };
    if (!s || !*s) return 4096;
    char *end = NULL;
    errno = 0;
    double db = strtod(s, &end);
    if (errno || !end || *end) return 4096;
    if (db < -12.0) db = -12.0;
    if (db > 12.0) db = 12.0;
    double shifted = db + 12.0;
    int idx = (int)shifted;
    if (idx < 0) idx = 0;
    if (idx >= 24) return kLut[24];
    double frac = shifted - (double)idx;
    return kLut[idx] + (int32_t)((double)(kLut[idx + 1] - kLut[idx]) * frac + 0.5);
}

static int read_exact_ex(int fd, void *dst, size_t len, int timeout_ms, int allow_idle_timeout) {
    uint8_t *out = (uint8_t *)dst;
    size_t got = 0;
    int64_t deadline = (timeout_ms >= 0) ? (now_ms() + timeout_ms) : -1;
    while (got < len) {
        if (g_stop) return RF_FATAL;
        if (deadline >= 0) {
            int64_t rem = deadline - now_ms();
            if (rem <= 0) {
                return (allow_idle_timeout && got == 0) ? RF_TIMEOUT : RF_FATAL;
            }
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, (int)rem);
            if (pr == 0) {
                return (allow_idle_timeout && got == 0) ? RF_TIMEOUT : RF_FATAL;
            }
            if (pr < 0) {
                if (errno == EINTR) continue;
                return RF_FATAL;
            }
        }
        ssize_t n = recv(fd, out + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return RF_FATAL;
    }
    return RF_OK;
}

static int write_exact(int fd, const void *src, size_t len, int timeout_ms) {
    const uint8_t *in = (const uint8_t *)src;
    size_t sent = 0;
    int64_t deadline = (timeout_ms >= 0) ? (now_ms() + timeout_ms) : -1;
    while (sent < len) {
        if (g_stop) return 0;
        if (deadline >= 0) {
            int64_t rem = deadline - now_ms();
            if (rem <= 0) return 0;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, (int)rem);
            if (pr == 0) return 0;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return 0;
            }
        }
        ssize_t n = send(fd, in + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return 0;
    }
    return 1;
}

static int send_frame(uint8_t type, const void *payload, uint32_t payload_len,
                      uint32_t generation, uint32_t seq, uint32_t trigger_seq, uint8_t flags) {
    FrameHeader hdr;
    hdr.magic[0] = MAGIC0;
    hdr.magic[1] = MAGIC1;
    hdr.type = type;
    hdr.flags = flags;
    hdr.generation = generation;
    hdr.seq = seq;
    hdr.trigger_seq = trigger_seq;
    hdr.payload_len = payload_len;

    pthread_mutex_lock(&g_tx_mu);
    int ok = 0;
    if (g_sock >= 0) {
        ok = write_exact(g_sock, &hdr, sizeof(hdr), 4000);
        if (ok && payload_len > 0 && payload) {
            ok = write_exact(g_sock, payload, payload_len, 4000);
        }
    }
    pthread_mutex_unlock(&g_tx_mu);
    return ok;
}

static int read_frame(int fd, FrameHeader *hdr, uint8_t **payload_out, int timeout_ms) {
    *payload_out = NULL;
    int r = read_exact_ex(fd, hdr, sizeof(*hdr), timeout_ms, 1);
    if (r != RF_OK) return r;
    if (hdr->magic[0] != MAGIC0 || hdr->magic[1] != MAGIC1) return RF_FATAL;
    if (hdr->payload_len > MAX_PAYLOAD_BYTES) return RF_FATAL;
    if (hdr->payload_len > 0) {
        uint8_t *buf = (uint8_t *)malloc(hdr->payload_len + 1);
        if (!buf) return RF_FATAL;
        if (read_exact_ex(fd, buf, hdr->payload_len, timeout_ms, 0) != RF_OK) {
            free(buf);
            return RF_FATAL;
        }
        buf[hdr->payload_len] = '\0';
        *payload_out = buf;
    }
    return RF_OK;
}

/* ---- Native Cached Greeting Loader (/data/lx06/greetings/<script>/greeting.cache) ---- */
static unsigned read_le(const uint8_t *b, unsigned n) {
    unsigned v = 0;
    while (n) v = (v << 8) | b[--n];
    return v;
}

static int valid_script_id(const char *s) {
    if (!s || !*s || s[0] == '.') return 0;
    size_t n = strlen(s);
    if (n > 64) return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    if (strstr(s, "..")) return 0;
    return 1;
}

static int load_local_greeting(const char *greeting_text) {
    if (!greeting_text || !*greeting_text || !g_playback_enabled) return 0;
    size_t tlen = strnlen(greeting_text, GREETING_TEXT_BYTES);
    if (tlen == 0 || tlen >= GREETING_TEXT_BYTES) return 0;

    const char *script_id = getenv("LX06_SCRIPT_ID");
    if (!script_id || !*script_id) script_id = getenv("CS_SCRIPT_ID");
    if (!script_id || !*script_id) script_id = "cascade_watch.sh";
    if (!valid_script_id(script_id)) return 0;

    char path[384];
    int pn = snprintf(path, sizeof(path), "%s/%s/%s", g_greeting_dir, script_id, GREETING_FILE);
    if (pn <= 0 || pn >= (int)sizeof(path)) return 0;

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (st.st_uid != 0 && st.st_uid != geteuid()) ||
        (st.st_mode & 0077) != 0 ||
        st.st_size < (off_t)(GREETING_TEXT_BYTES + 44u) ||
        st.st_size > (off_t)(GREETING_TEXT_BYTES + GREETING_WAV_MAX)) {
        close(fd);
        return 0;
    }

    char stored[GREETING_TEXT_BYTES];
    if (pread(fd, stored, sizeof(stored), 0) != (ssize_t)sizeof(stored) ||
        memcmp(stored, greeting_text, tlen + 1) != 0) {
        close(fd);
        return 0;
    }

    uint8_t hdr[44];
    if (pread(fd, hdr, sizeof(hdr), (off_t)GREETING_TEXT_BYTES) != (ssize_t)sizeof(hdr)) {
        close(fd);
        return 0;
    }
    unsigned rate = read_le(hdr + 24, 4);
    unsigned channels = read_le(hdr + 22, 2);
    unsigned bytes = read_le(hdr + 40, 4);
    if (memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVEfmt ", 8) != 0 ||
        memcmp(hdr + 36, "data", 4) != 0 ||
        read_le(hdr + 16, 4) != 16 ||
        read_le(hdr + 20, 2) != 1 ||
        read_le(hdr + 34, 2) != 16 ||
        (channels != 1 && channels != 2) ||
        (rate != 8000 && rate != 16000 && rate != 24000 && rate != 48000) ||
        read_le(hdr + 32, 2) != channels * 2 ||
        read_le(hdr + 28, 4) != rate * channels * 2 ||
        bytes == 0 || (bytes % (channels * 2)) != 0 ||
        bytes != (unsigned)(st.st_size - (off_t)(GREETING_TEXT_BYTES + 44u)) ||
        read_le(hdr + 4, 4) != bytes + 36u) {
        close(fd);
        return 0;
    }

    uint8_t *pcm = (uint8_t *)malloc(bytes);
    if (!pcm) {
        close(fd);
        return 0;
    }
    size_t got = 0;
    off_t base_off = (off_t)(GREETING_TEXT_BYTES + 44u);
    while (got < bytes) {
        ssize_t n = pread(fd, pcm + got, bytes - got, base_off + (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(pcm);
            close(fd);
            return 0;
        }
        got += (size_t)n;
    }
    close(fd);

    g_greeting_pcm = pcm;
    g_greeting_len = bytes;
    g_greeting_rate = rate;
    g_greeting_channels = channels;
    g_greeting_duration_ms = (int)((uint64_t)bytes * 1000ULL / ((uint64_t)rate * channels * 2ULL));
    return 1;
}

/* ---- Playback Queue + aplay Worker (decoupled from blocking I/O) ---- */
#define PLAY_QUEUE_CAP 128

typedef struct {
    uint8_t is_drain;
    uint8_t notify;
    uint8_t *data;
    uint32_t len;
    uint32_t generation;
    uint32_t seq;
} PlayItem;

static pthread_mutex_t g_play_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_play_cv;
static PlayItem g_play_q[PLAY_QUEUE_CAP];
static int g_play_head = 0, g_play_tail = 0, g_play_count = 0;
static uint32_t g_play_gen = 1;
static uint32_t g_last_audio_gen = 0;
static uint32_t g_local_drop_gen = 0;
static uint32_t g_interrupt_epoch = 0;

/* Local greeting & tail protection state (protected by g_play_mu) */
static int g_local_greeting_active = 0;
static int g_suppress_ax5_wake_cue = 0;
static int64_t g_suppress_deadline_ms = 0;
static int64_t g_post_greeting_mute_until_ms = 0;
static int64_t g_playback_tail_until_ms = 0;

/* g_aplay_fd is exclusively owned by play_thread_fn.
 * g_aplay_pid is guarded by g_aplay_pid_mu so other threads can signal SIGTERM
 * immediately without holding g_play_mu or racing with waitpid(). */
static pthread_mutex_t g_aplay_pid_mu = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_aplay_pid = -1;
static int g_aplay_fd = -1;

static void init_monotonic_cond(pthread_cond_t *cv) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    (void)pthread_cond_init(cv, &attr);
    pthread_condattr_destroy(&attr);
}

static struct timespec monotonic_deadline_ms(int delta_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += delta_ms / 1000;
    ts.tv_nsec += (long)(delta_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static int is_gen_stale_locked(uint32_t gen) {
    if (gen < g_play_gen) return 1;
    if (g_local_drop_gen > 0 && gen <= g_local_drop_gen) return 1;
    return 0;
}

static uint32_t current_interrupt_epoch(void) {
    pthread_mutex_lock(&g_play_mu);
    uint32_t ep = g_interrupt_epoch;
    pthread_mutex_unlock(&g_play_mu);
    return ep;
}

static int is_playback_active(void) {
    pthread_mutex_lock(&g_aplay_pid_mu);
    int active = 0;
    if (g_aplay_pid > 0) {
        int status = 0;
        pid_t r = waitpid(g_aplay_pid, &status, WNOHANG);
        if (r == g_aplay_pid || (r < 0 && errno == ECHILD)) {
            g_aplay_pid = -1;
            active = 0;
        } else {
            active = 1;
        }
    }
    pthread_mutex_unlock(&g_aplay_pid_mu);
    return active;
}

static void aplay_signal_stop(void) {
    pthread_mutex_lock(&g_aplay_pid_mu);
    if (g_aplay_pid > 0) {
        kill(g_aplay_pid, SIGTERM);
    }
    pthread_mutex_unlock(&g_aplay_pid_mu);
}

static void send_chunk_ack(uint32_t generation, uint32_t seq, uint8_t result, uint32_t freed_bytes) {
    ChunkAckPayload ack;
    memset(&ack, 0, sizeof(ack));
    ack.result = result;
    ack.freed_bytes = freed_bytes;
    (void)send_frame(FT_CHUNK_ACK, &ack, sizeof(ack), generation, seq, 0, 0);
}

/* Called exclusively by play_thread_fn (without holding g_play_mu).
 * Returns 1 if drained cleanly without escalation/interrupt, 0 otherwise. */
static int aplay_stop_owner(int kill_now, uint32_t my_epoch) {
    if (g_aplay_fd >= 0) {
        close(g_aplay_fd);
        g_aplay_fd = -1;
    }

    pthread_mutex_lock(&g_aplay_pid_mu);
    pid_t pid = g_aplay_pid;
    if (pid > 0 && kill_now) {
        kill(pid, SIGTERM);
    }
    pthread_mutex_unlock(&g_aplay_pid_mu);
    if (pid <= 0) return !kill_now;

    int escalated = kill_now;
    int64_t deadline = now_ms() + (kill_now ? 150 : 4000);
    while (now_ms() < deadline) {
        if (!escalated && (g_stop || current_interrupt_epoch() != my_epoch)) {
            escalated = 1;
            aplay_signal_stop();
            int64_t kill_dl = now_ms() + 150;
            if (kill_dl < deadline) deadline = kill_dl;
        }
        int status = 0;
        int reaped = 0;
        pthread_mutex_lock(&g_aplay_pid_mu);
        if (g_aplay_pid > 0) {
            pid_t r = waitpid(g_aplay_pid, &status, WNOHANG);
            if (r == g_aplay_pid || (r < 0 && errno == ECHILD)) {
                g_aplay_pid = -1;
                reaped = 1;
            }
        } else {
            reaped = 1;
        }
        pthread_mutex_unlock(&g_aplay_pid_mu);
        if (reaped) return !escalated;
        usleep(10000);
    }

    pthread_mutex_lock(&g_aplay_pid_mu);
    if (g_aplay_pid > 0) {
        kill(g_aplay_pid, SIGKILL);
        waitpid(g_aplay_pid, NULL, 0);
        g_aplay_pid = -1;
    }
    pthread_mutex_unlock(&g_aplay_pid_mu);
    return 0;
}

/* Called exclusively by play_thread_fn (without holding g_play_mu). */
static int aplay_start_fmt(unsigned rate, unsigned channels) {
    if (g_aplay_fd >= 0) {
        if (is_playback_active()) return 1;
        close(g_aplay_fd);
        g_aplay_fd = -1;
    }
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return 0;
    char rate_s[16], ch_s[8];
    snprintf(rate_s, sizeof(rate_s), "%u", rate);
    snprintf(ch_s, sizeof(ch_s), "%u", channels);

    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return 0;
    }
    if (pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent_pid) _exit(127);
        reset_child_signals();
        if (dup2(pfd[0], STDIN_FILENO) < 0) _exit(127);
        int nullfd = open("/dev/null", O_WRONLY);
        if (nullfd >= 0) {
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if (nullfd > 2) close(nullfd);
        }
        close_nonstd_fds();
        execlp(g_aplay_bin, g_aplay_bin, "-q", "-D", g_alsa_device,
               "-t", "raw", "-f", "S16_LE", "-r", rate_s, "-c", ch_s, (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);
    (void)fcntl(pfd[1], F_SETFL, O_NONBLOCK);
    pthread_mutex_lock(&g_aplay_pid_mu);
    g_aplay_pid = pid;
    pthread_mutex_unlock(&g_aplay_pid_mu);
    g_aplay_fd = pfd[1];
    return 1;
}

static int aplay_ensure_started(void) {
    return aplay_start_fmt(24000, 1);
}

/* Non-blocking interrupt callable from any thread (main, mic_thread, shutdown).
 * local_barge=1: local SIGUSR2 barge-in (cancels <= g_last_audio_gen without bumping g_play_gen).
 * local_barge=0: server FT_AUDIO_INTERRUPT carrying new_gen. */
static void play_interrupt(uint32_t new_gen, int local_barge) {
    PlayItem canceled[PLAY_QUEUE_CAP];
    int n_canceled = 0;

    pthread_mutex_lock(&g_play_mu);
    g_local_greeting_active = 0;
    g_suppress_ax5_wake_cue = 0;
    g_post_greeting_mute_until_ms = 0;
    if (local_barge) {
        if (g_last_audio_gen > g_local_drop_gen) {
            g_local_drop_gen = g_last_audio_gen;
        }
    } else if (new_gen > 0) {
        if (new_gen > g_play_gen) g_play_gen = new_gen;
        if (new_gen > g_local_drop_gen) g_local_drop_gen = 0;
    } else {
        if (g_last_audio_gen > g_local_drop_gen) {
            g_local_drop_gen = g_last_audio_gen;
        }
    }
    g_interrupt_epoch++;
    while (g_play_count > 0) {
        canceled[n_canceled++] = g_play_q[g_play_head];
        g_play_head = (g_play_head + 1) % PLAY_QUEUE_CAP;
        g_play_count--;
    }
    pthread_cond_broadcast(&g_play_cv);
    pthread_mutex_unlock(&g_play_mu);

    aplay_signal_stop();

    for (int i = 0; i < n_canceled; ++i) {
        if (canceled[i].is_drain) {
            uint8_t ok = 0;
            (void)send_frame(FT_DRAIN_ACK, &ok, 1, canceled[i].generation, canceled[i].seq, 0, 0);
        } else {
            if (canceled[i].notify) {
                send_chunk_ack(canceled[i].generation, canceled[i].seq, 1, canceled[i].len);
            }
            free(canceled[i].data);
        }
    }
}

static void play_local_greeting_once(void) {
    if (!g_greeting_pcm || g_greeting_len == 0) return;

    uint32_t my_epoch = current_interrupt_epoch();
    int interrupted = 0;
    if (aplay_start_fmt(g_greeting_rate, g_greeting_channels)) {
        const uint8_t *p = g_greeting_pcm;
        size_t rem = g_greeting_len;
        while (rem > 0) {
            if (g_stop || current_interrupt_epoch() != my_epoch) {
                interrupted = 1;
                break;
            }
            struct pollfd pfd = { .fd = g_aplay_fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, 50);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            ssize_t w = write(g_aplay_fd, p, rem);
            if (w > 0) {
                p += w;
                rem -= (size_t)w;
            } else if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                continue;
            } else {
                break;
            }
        }
        (void)aplay_stop_owner(interrupted ? 1 : 0, my_epoch);
    }

    free(g_greeting_pcm);
    g_greeting_pcm = NULL;
    g_greeting_len = 0;

    int64_t now = now_ms();
    pthread_mutex_lock(&g_play_mu);
    g_local_greeting_active = 0;
    if (!interrupted && !g_stop && g_tail_mute_ms > 0) {
        g_post_greeting_mute_until_ms = now + g_tail_mute_ms;
    }
    if (g_suppress_ax5_wake_cue && g_suppress_deadline_ms > now + 350) {
        /* Any AX5 prewarmed wake reply arrives right after HELLO_ACK; tighten remaining window. */
        g_suppress_deadline_ms = now + 350;
    }
    pthread_mutex_unlock(&g_play_mu);

    if (!interrupted && !g_stop) {
        (void)lx06_dialog_light(LX06_LIGHT_LISTENING);
    }
}

static void *play_thread_fn(void *arg) {
    (void)arg;
    play_local_greeting_once();

    while (!g_stop) {
        PlayItem item;
        int item_stale = 0;
        uint32_t my_epoch = 0;

        pthread_mutex_lock(&g_play_mu);
        while (!g_stop && g_play_count == 0) {
            struct timespec ts = monotonic_deadline_ms(200);
            pthread_cond_timedwait(&g_play_cv, &g_play_mu, &ts);
        }
        if (g_stop) {
            pthread_mutex_unlock(&g_play_mu);
            break;
        }
        my_epoch = g_interrupt_epoch;
        item = g_play_q[g_play_head];
        g_play_head = (g_play_head + 1) % PLAY_QUEUE_CAP;
        g_play_count--;
        item_stale = is_gen_stale_locked(item.generation);
        pthread_mutex_unlock(&g_play_mu);

        if (item.is_drain) {
            if (item_stale) {
                uint8_t ok = 0;
                (void)send_frame(FT_DRAIN_ACK, &ok, 1, item.generation, item.seq, 0, 0);
            } else {
                int drained = aplay_stop_owner(0, my_epoch);
                pthread_mutex_lock(&g_play_mu);
                if (drained && g_tail_mute_ms > 0) {
                    g_playback_tail_until_ms = now_ms() + g_tail_mute_ms;
                }
                uint8_t ok = (drained && !is_gen_stale_locked(item.generation) && !g_stop) ? 1 : 0;
                pthread_mutex_unlock(&g_play_mu);
                (void)send_frame(FT_DRAIN_ACK, &ok, 1, item.generation, item.seq, 0, 0);
            }
            continue;
        }

        uint8_t res = 0;
        if (item_stale) {
            res = 1;
        } else {
            int retried = 0;
retry_chunk:
            res = 0;
            if (!aplay_ensure_started()) {
                res = 2;
            } else {
                const uint8_t *p = item.data;
                size_t rem = item.len;
                while (rem > 0) {
                    if (g_stop || current_interrupt_epoch() != my_epoch) {
                        res = 1;
                        aplay_stop_owner(1, my_epoch);
                        break;
                    }
                    struct pollfd pfd = { .fd = g_aplay_fd, .events = POLLOUT };
                    int pr = poll(&pfd, 1, 50);
                    if (pr == 0) continue;
                    if (pr < 0) {
                        if (errno == EINTR) continue;
                        res = 2;
                        aplay_stop_owner(1, my_epoch);
                        break;
                    }
                    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        int interrupted = (g_stop || current_interrupt_epoch() != my_epoch);
                        aplay_stop_owner(1, my_epoch);
                        if (!interrupted && !retried && rem == item.len) {
                            retried = 1;
                            goto retry_chunk;
                        }
                        res = interrupted ? 1 : 2;
                        break;
                    }
                    ssize_t w = write(g_aplay_fd, p, rem);
                    if (w > 0) {
                        p += w;
                        rem -= (size_t)w;
                    } else if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                        continue;
                    } else {
                        int interrupted = (g_stop || current_interrupt_epoch() != my_epoch);
                        aplay_stop_owner(1, my_epoch);
                        if (!interrupted && !retried && rem == item.len) {
                            retried = 1;
                            goto retry_chunk;
                        }
                        res = interrupted ? 1 : 2;
                        break;
                    }
                }
            }
        }

        if (item.notify) {
            send_chunk_ack(item.generation, item.seq, res, item.len);
        }
        free(item.data);
    }

    aplay_stop_owner(1, 0);
    pthread_mutex_lock(&g_play_mu);
    while (g_play_count > 0) {
        if (!g_play_q[g_play_head].is_drain) {
            free(g_play_q[g_play_head].data);
        }
        g_play_head = (g_play_head + 1) % PLAY_QUEUE_CAP;
        g_play_count--;
    }
    pthread_mutex_unlock(&g_play_mu);
    return NULL;
}

/* ---- Mic Uplink Thread (reads 16kHz mono S16_LE from processed-mic-read FIFO) ---- */
typedef struct {
    const char *fifo_path;
} MicArg;

static void apply_input_gain(int16_t *samples, size_t count, int32_t gain_q12) {
    if (gain_q12 == 4096) return;
    for (size_t i = 0; i < count; ++i) {
        int32_t s = samples[i];
        int32_t scaled = (s * gain_q12 + (s >= 0 ? 2048 : -2048)) >> 12;
        if (scaled > 32767) scaled = 32767;
        else if (scaled < -32768) scaled = -32768;
        samples[i] = (int16_t)scaled;
    }
}

static void *mic_thread_fn(void *arg) {
    const char *fifo_path = ((MicArg *)arg)->fifo_path;
    int fd = -1;
    for (int i = 0; i < 50 && !g_stop; ++i) {
        fd = open(fifo_path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) break;
        if (errno == EINTR && g_stop) break;
        usleep(50000);
    }
    if (fd < 0) {
        if (!g_stop) {
            fprintf(stderr, "cascade-bridge: failed to open mic fifo %s\n", fifo_path);
            g_stop = 1;
        }
        return NULL;
    }

    /* 90ms @ 16kHz mono S16_LE = 2880 bytes */
    enum { FRAME_BYTES = 2880 };
    uint8_t pkt[sizeof(AudioUpMeta) + FRAME_BYTES];
    uint64_t total_samples = 0;

    while (!g_stop) {
        if (g_barge_in) {
            g_barge_in = 0;
            play_interrupt(0, 1);
            (void)lx06_dialog_light(LX06_LIGHT_INTERRUPTED);
            (void)send_frame(FT_WAKE_BARGE_IN, NULL, 0, 0, ++g_up_seq, 0, 0);
        }

        size_t got = 0;
        while (got < FRAME_BYTES && !g_stop) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, 100);
            if (pr == 0) {
                if (g_barge_in) break;
                continue;
            }
            if (pr < 0) {
                if (errno == EINTR) {
                    if (g_barge_in) break;
                    continue;
                }
                goto done;
            }
            ssize_t n = read(fd, pkt + sizeof(AudioUpMeta) + got, FRAME_BYTES - got);
            if (n > 0) {
                got += (size_t)n;
            } else if (n == 0) {
                goto done;
            } else if (errno == EINTR) {
                if (g_barge_in) break;
            } else {
                goto done;
            }
        }
        if (got < FRAME_BYTES) continue;

        int64_t t_now = now_ms();
        int mute_local = 0;
        int ref_tail = 0;
        pthread_mutex_lock(&g_play_mu);
        if (g_local_greeting_active || t_now < g_post_greeting_mute_until_ms) {
            mute_local = 1;
        }
        if (t_now < g_playback_tail_until_ms) {
            ref_tail = 1;
        }
        pthread_mutex_unlock(&g_play_mu);

        uint8_t *pcm_dst = pkt + sizeof(AudioUpMeta);
        if (mute_local || ref_tail) {
            memset(pcm_dst, 0, FRAME_BYTES);
        } else if (g_input_gain_q12 != 4096) {
            int16_t aligned[FRAME_BYTES / 2];
            memcpy(aligned, pcm_dst, FRAME_BYTES);
            apply_input_gain(aligned, FRAME_BYTES / 2, g_input_gain_q12);
            memcpy(pcm_dst, aligned, FRAME_BYTES);
        }

        AudioUpMeta meta;
        meta.capture_generation = 1;
        meta.first_sample = total_samples;
        memcpy(pkt, &meta, sizeof(meta));
        total_samples += FRAME_BYTES / 2;

        uint8_t flags = (mute_local || ref_tail || is_playback_active()) ? FLAG_REF_PLAYING : 0;
        if (!send_frame(FT_AUDIO_UP, pkt, (uint32_t)sizeof(pkt), 0, ++g_up_seq, 0, flags)) {
            g_stop = 1;
            break;
        }
    }

done:
    close(fd);
    if (!g_stop) {
        fprintf(stderr, "cascade-bridge: mic fifo closed/error; stopping session\n");
        g_stop = 1;
        pthread_mutex_lock(&g_tx_mu);
        if (g_sock >= 0) {
            (void)shutdown(g_sock, SHUT_RD);
        }
        pthread_mutex_unlock(&g_tx_mu);
    }
    return NULL;
}

/* ---- Minimal Safe JSON Parser & Escaper (UTF-16 surrogate pairs supported) ---- */
static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int parse_hex4(const char *p, uint32_t *out) {
    int h0 = hex_val(p[0]), h1 = hex_val(p[1]), h2 = hex_val(p[2]), h3 = hex_val(p[3]);
    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return 0;
    *out = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
    return 1;
}

static size_t encode_utf8(uint32_t cp, char *dst, size_t avail) {
    if (cp < 0x80u) {
        if (avail < 1) return 0;
        dst[0] = (char)cp;
        return 1;
    } else if (cp < 0x800u) {
        if (avail < 2) return 0;
        dst[0] = (char)(0xC0u | (cp >> 6));
        dst[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    } else if (cp < 0x10000u) {
        if (avail < 3) return 0;
        dst[0] = (char)(0xE0u | (cp >> 12));
        dst[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    } else if (cp <= 0x10FFFFu) {
        if (avail < 4) return 0;
        dst[0] = (char)(0xF0u | (cp >> 18));
        dst[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        dst[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static size_t utf8_trim_incomplete(const char *s, size_t len) {
    if (len == 0) return 0;
    size_t i = len;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0) return 0;
    unsigned char lead = (unsigned char)s[i - 1];
    size_t expected = 1;
    if ((lead & 0x80u) == 0x00u) expected = 1;
    else if ((lead & 0xE0u) == 0xC0u) expected = 2;
    else if ((lead & 0xF0u) == 0xE0u) expected = 3;
    else if ((lead & 0xF8u) == 0xF0u) expected = 4;
    else return i - 1;
    size_t have = len - (i - 1);
    return (have < expected) ? (i - 1) : len;
}

static const char *json_decode_string(const char *p, char *out, size_t out_cap, int *truncated) {
    int local_trunc = 0;
    if (truncated) *truncated = 0;
    if (*p != '"') return NULL;
    p++;
    size_t w = 0;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p) return NULL;
            char c = *p++;
            if (c == 'u') {
                if (!p[0] || !p[1] || !p[2] || !p[3]) return NULL;
                uint32_t cp = 0;
                if (!parse_hex4(p, &cp)) return NULL;
                p += 4;
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    if (p[0] == '\\' && p[1] == 'u' && p[2] && p[3] && p[4] && p[5]) {
                        uint32_t low = 0;
                        if (parse_hex4(p + 2, &low) && low >= 0xDC00u && low <= 0xDFFFu) {
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                            p += 6;
                        } else {
                            continue;
                        }
                    } else {
                        continue;
                    }
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    continue;
                }
                if (cp >= 32u && out && out_cap > 0) {
                    size_t added = encode_utf8(cp, out + w, out_cap - 1 - w);
                    if (added == 0) {
                        local_trunc = 1;
                    } else {
                        w += added;
                    }
                }
                continue;
            }
            if (c == 'n' || c == 'r' || c == 't') c = ' ';
            else if (c == 'b' || c == 'f') continue;
            if (out && out_cap > 0 && (unsigned char)c >= 32) {
                if (w + 1 < out_cap) out[w++] = c;
                else local_trunc = 1;
            }
        } else {
            if ((unsigned char)*p < 32) return NULL;
            if (out && out_cap > 0) {
                if (w + 1 < out_cap) out[w++] = *p;
                else local_trunc = 1;
            }
            p++;
        }
    }
    if (*p != '"') return NULL;
    if (out && out_cap > 0) {
        if (local_trunc) {
            w = utf8_trim_incomplete(out, w);
        }
        out[w] = '\0';
    }
    if (truncated) *truncated = local_trunc;
    return p + 1;
}

static const char *json_skip_value(const char *p, int depth) {
    if (depth > 32) return NULL;
    p = json_skip_ws(p);
    if (*p == '"') {
        return json_decode_string(p, NULL, 0, NULL);
    }
    if (*p == '{') {
        p = json_skip_ws(p + 1);
        if (*p == '}') return p + 1;
        for (;;) {
            p = json_decode_string(p, NULL, 0, NULL);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p != ':') return NULL;
            p = json_skip_value(p + 1, depth + 1);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p == ',') {
                p = json_skip_ws(p + 1);
                continue;
            }
            if (*p == '}') return p + 1;
            return NULL;
        }
    }
    if (*p == '[') {
        p = json_skip_ws(p + 1);
        if (*p == ']') return p + 1;
        for (;;) {
            p = json_skip_value(p, depth + 1);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p == ',') {
                p = json_skip_ws(p + 1);
                continue;
            }
            if (*p == ']') return p + 1;
            return NULL;
        }
    }
    const char *start = p;
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return (p > start) ? p : NULL;
}

static const char *json_find_field(const char *json, const char *key) {
    if (!json || !key) return NULL;
    const char *p = json_skip_ws(json);
    if (*p != '{') return NULL;
    p = json_skip_ws(p + 1);
    if (*p == '}') return NULL;

    char cur_key[64];
    for (;;) {
        int key_trunc = 0;
        p = json_decode_string(p, cur_key, sizeof(cur_key), &key_trunc);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        p = json_skip_ws(p + 1);

        if (!key_trunc && strcmp(cur_key, key) == 0) {
            return p;
        }
        p = json_skip_value(p, 1);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p == ',') {
            p = json_skip_ws(p + 1);
            continue;
        }
        return NULL;
    }
}

static int json_get_string(const char *json, const char *key, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    const char *v = json_find_field(json, key);
    if (!v || *v != '"') return 0;
    return json_decode_string(v, out, out_cap, NULL) != NULL ? 1 : 0;
}

static int json_get_int(const char *json, const char *key, int *out) {
    const char *v = json_find_field(json, key);
    if (!v) return 0;
    if (*v != '-' && (*v < '0' || *v > '9')) return 0;
    char *end = NULL;
    errno = 0;
    long n = strtol(v, &end, 10);
    if (errno || !end || end == v) return 0;
    if (out) *out = (int)n;
    return 1;
}

static int json_get_bool(const char *json, const char *key, int *out) {
    const char *v = json_find_field(json, key);
    if (!v) return 0;
    if (strncmp(v, "true", 4) == 0) {
        if (out) *out = 1;
        return 1;
    }
    if (strncmp(v, "false", 5) == 0) {
        if (out) *out = 0;
        return 1;
    }
    int iv = 0;
    if (json_get_int(json, key, &iv)) {
        if (out) *out = iv ? 1 : 0;
        return 1;
    }
    return 0;
}

static int json_get_raw_object(const char *json, const char *key, char *out, size_t out_cap) {
    if (!out || out_cap < 3) return 0;
    out[0] = '\0';
    const char *v = json_find_field(json, key);
    if (!v || *v != '{') return 0;
    const char *end = json_skip_value(v, 0);
    if (!end) return 0;
    size_t len = (size_t)(end - v);
    if (len >= out_cap) return 0;
    memcpy(out, v, len);
    out[len] = '\0';
    return 1;
}

static int buf_append_raw(char *dst, size_t cap, size_t *used, const char *s, size_t n) {
    if (*used + n >= cap) return 0;
    memcpy(dst + *used, s, n);
    *used += n;
    dst[*used] = '\0';
    return 1;
}

static int buf_append_str(char *dst, size_t cap, size_t *used, const char *s) {
    return buf_append_raw(dst, cap, used, s, strlen(s));
}

static int buf_append_json_str(char *dst, size_t cap, size_t *used, const char *s) {
    if (!buf_append_raw(dst, cap, used, "\"", 1)) return 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
        if (*p == '"' || *p == '\\') {
            char esc[2] = { '\\', (char)*p };
            if (!buf_append_raw(dst, cap, used, esc, 2)) return 0;
        } else if (*p == '\n') {
            if (!buf_append_raw(dst, cap, used, "\\n", 2)) return 0;
        } else if (*p == '\r') {
            if (!buf_append_raw(dst, cap, used, "\\r", 2)) return 0;
        } else if (*p == '\t') {
            if (!buf_append_raw(dst, cap, used, "\\t", 2)) return 0;
        } else if (*p < 32) {
            char u[8];
            int un = snprintf(u, sizeof(u), "\\u%04x", (unsigned)*p);
            if (un <= 0 || !buf_append_raw(dst, cap, used, u, (size_t)un)) return 0;
        } else {
            if (!buf_append_raw(dst, cap, used, (const char *)p, 1)) return 0;
        }
    }
    return buf_append_raw(dst, cap, used, "\"", 1);
}

/* ---- Dynamic MCP Script Discovery (matching doubao_watch.sh / xz_watch.sh rc134) ---- */
static int valid_mcp_script_name(const char *s) {
    if (!valid_script_id(s)) return 0;
    size_t n = strlen(s);
    return n > 3 && strcmp(s + n - 3, ".sh") == 0;
}

static int inspect_mcp_script(const char *apps_dir, const char *name, McpEntry *out) {
    memset(out, 0, sizeof(*out));
    if (!valid_mcp_script_name(name)) return 0;
    int pn = snprintf(out->path, sizeof(out->path), "%s/%s", apps_dir, name);
    if (pn <= 0 || pn >= (int)sizeof(out->path)) return 0;

    int fd = open(out->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return 0;
    }
    char hdr[2048];
    ssize_t got = read(fd, hdr, sizeof(hdr) - 1);
    close(fd);
    if (got <= 0) return 0;
    hdr[got] = '\0';

    int is_home = 0, is_music = 0, has_ch = 0, xiaoai_native = 0, skip_title = 0;
    char tool_name[68] = "";
    char desc[512] = "";
    char *line = hdr;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        size_t l = strlen(line);
        while (l > 0 && line[l - 1] == '\r') line[--l] = '\0';
        if (strcmp(line, "# LX06-HOME-MCP: 1") == 0) is_home = 1;
        else if (strcmp(line, "# LX06-MUSIC-MCP: 1") == 0) is_music = 1;
        else if (strcmp(line, "# LX06-MCP-XIAOAI-REPLY: native") == 0) xiaoai_native = 1;
        else if (strcmp(line, "# LX06-MUSIC-MCP-SKIP-TITLE: 1") == 0) skip_title = 1;
        else if (strncmp(line, "# LX06-MCP-TOOL: ", 17) == 0)
            snprintf(tool_name, sizeof(tool_name), "%s", line + 17);
        else if (strncmp(line, "# LX06-MCP-DESCRIPTION: ", 24) == 0)
            snprintf(desc, sizeof(desc), "%s", line + 24);
        else if (strncmp(line, "# LX06-MCP-CHANNEL-WORDS: ", 26) == 0)
            has_ch = 1;
        line = nl ? nl + 1 : NULL;
    }

    snprintf(out->script, sizeof(out->script), "%s", name);
    out->has_channel_words = has_ch;
    out->xiaoai_reply_native = xiaoai_native;
    out->music_skip_title = skip_title;
    if (is_home) {
        out->kind = MCP_KIND_HOME;
        snprintf(out->tool_name, sizeof(out->tool_name), "self.smart_home.control");
        snprintf(out->openai_name, sizeof(out->openai_name), "mijia_home_control");
        snprintf(out->description, sizeof(out->description), "%s",
                 desc[0] ? desc : "控制米家智能家居设备及音箱音量。");
        return 1;
    }
    if (is_music) {
        out->kind = MCP_KIND_MUSIC;
        snprintf(out->tool_name, sizeof(out->tool_name), "self.music.playback");
        snprintf(out->openai_name, sizeof(out->openai_name), "online_music");
        snprintf(out->description, sizeof(out->description), "%s",
                 desc[0] ? desc : "播放或控制在线音乐。");
        return 1;
    }
    if (tool_name[0]) {
        out->kind = MCP_KIND_GENERIC;
        snprintf(out->tool_name, sizeof(out->tool_name), "%s", tool_name);
        size_t o = 0;
        for (const char *p = tool_name; *p && o + 1 < sizeof(out->openai_name); ++p) {
            unsigned char c = (unsigned char)*p;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-') {
                out->openai_name[o++] = (char)c;
            } else {
                out->openai_name[o++] = '_';
            }
        }
        out->openai_name[o] = '\0';
        snprintf(out->description, sizeof(out->description), "%s",
                 desc[0] ? desc : "调用本地 MCP 扩展脚本。");
        return 1;
    }
    return 0;
}

static void load_mcp_registry(void) {
    g_mcp_count = 0;
    const char *mcp_env = getenv("CS_MCP_SCRIPTS");
    if (mcp_env != NULL) {
        g_mcp_explicit = 1;
        const char *p = json_skip_ws(mcp_env);
        if (*p != '[') return;
        p = json_skip_ws(p + 1);
        if (*p == ']') return;

        while (*p && g_mcp_count < MAX_MCP_ENTRIES) {
            char name[80] = "";
            const char *next = NULL;
            if (*p == '"') {
                next = json_decode_string(p, name, sizeof(name), NULL);
            } else if (*p == '{') {
                next = json_skip_value(p, 0);
                if (next) {
                    size_t obj_len = (size_t)(next - p);
                    if (obj_len < 512) {
                        char obj[512];
                        memcpy(obj, p, obj_len);
                        obj[obj_len] = '\0';
                        char fields_obj[384];
                        if (json_get_raw_object(obj, "fields", fields_obj, sizeof(fields_obj))) {
                            (void)json_get_string(fields_obj, "script", name, sizeof(name));
                        }
                        if (!name[0]) {
                            (void)json_get_string(obj, "script", name, sizeof(name));
                        }
                    }
                }
            }
            if (!next) break;
            if (name[0]) {
                int dup = 0;
                for (int k = 0; k < g_mcp_count; ++k) {
                    if (strcmp(g_mcp_entries[k].script, name) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    McpEntry e;
                    if (inspect_mcp_script(g_apps_dir, name, &e)) {
                        g_mcp_entries[g_mcp_count++] = e;
                    }
                }
            }
            p = json_skip_ws(next);
            if (*p == ',') {
                p = json_skip_ws(p + 1);
                continue;
            }
            break;
        }
        return;
    }

    /* Backward-compatible fallback when CS_MCP_SCRIPTS is not configured. */
    g_mcp_explicit = 0;
    if (g_mijia_script && *g_mijia_script && access(g_mijia_script, R_OK) == 0) {
        McpEntry *e = &g_mcp_entries[g_mcp_count++];
        memset(e, 0, sizeof(*e));
        e->kind = MCP_KIND_HOME;
        const char *slash = strrchr(g_mijia_script, '/');
        snprintf(e->script, sizeof(e->script), "%s", slash ? slash + 1 : g_mijia_script);
        snprintf(e->path, sizeof(e->path), "%s", g_mijia_script);
        snprintf(e->tool_name, sizeof(e->tool_name), "self.smart_home.control");
        snprintf(e->openai_name, sizeof(e->openai_name), "mijia_home_control");
        snprintf(e->description, sizeof(e->description), "控制米家智能家居设备及音箱音量。");
    }
    if (g_music_script && *g_music_script && access(g_music_script, R_OK) == 0 &&
        g_mcp_count < MAX_MCP_ENTRIES) {
        McpEntry *e = &g_mcp_entries[g_mcp_count++];
        memset(e, 0, sizeof(*e));
        e->kind = MCP_KIND_MUSIC;
        const char *slash = strrchr(g_music_script, '/');
        snprintf(e->script, sizeof(e->script), "%s", slash ? slash + 1 : g_music_script);
        snprintf(e->path, sizeof(e->path), "%s", g_music_script);
        snprintf(e->tool_name, sizeof(e->tool_name), "self.music.playback");
        snprintf(e->openai_name, sizeof(e->openai_name), "online_music");
        snprintf(e->description, sizeof(e->description), "播放或控制在线音乐。");
    }
}

static const McpEntry *find_mcp_by_kind(int kind) {
    for (int i = 0; i < g_mcp_count; ++i) {
        if (g_mcp_entries[i].kind == kind) return &g_mcp_entries[i];
    }
    return NULL;
}

static const McpEntry *find_mcp_by_name(const char *tool) {
    if (!tool || !*tool) return NULL;
    for (int i = 0; i < g_mcp_count; ++i) {
        if (strcmp(g_mcp_entries[i].tool_name, tool) == 0 ||
            strcmp(g_mcp_entries[i].openai_name, tool) == 0 ||
            strcmp(g_mcp_entries[i].script, tool) == 0) {
            return &g_mcp_entries[i];
        }
    }
    return NULL;
}

/* ---- Local Subprocess Runner (minimal allowlisted env, pgroup kill on stop/timeout) ---- */
static char **build_rpc_env(const char *const *extra_kvs) {
    static const char *const kAllowedPrefixes[] = {
        "PATH=",
        "LD_LIBRARY_PATH=",
        "HOME=",
        "TMPDIR=",
        "LANG=",
        "LC_ALL=",
        "TZ=",
    };
    size_t extra_cnt = 0;
    if (extra_kvs) {
        while (extra_kvs[extra_cnt]) extra_cnt++;
    }
    size_t cap = (sizeof(kAllowedPrefixes) / sizeof(kAllowedPrefixes[0])) + extra_cnt + 3;
    char **envp = (char **)calloc(cap, sizeof(char *));
    if (!envp) return NULL;

    size_t w = 0;
    int has_path = 0, has_ld = 0;
    if (environ) {
        for (size_t i = 0; environ[i]; ++i) {
            for (size_t k = 0; k < sizeof(kAllowedPrefixes) / sizeof(kAllowedPrefixes[0]); ++k) {
                size_t plen = strlen(kAllowedPrefixes[k]);
                if (strncmp(environ[i], kAllowedPrefixes[k], plen) == 0) {
                    envp[w++] = environ[i];
                    if (k == 0) has_path = 1;
                    if (k == 1) has_ld = 1;
                    break;
                }
            }
        }
    }
    if (!has_path) envp[w++] = "PATH=/usr/bin:/bin";
    if (!has_ld) envp[w++] = "LD_LIBRARY_PATH=/usr/lib";
    for (size_t i = 0; i < extra_cnt; ++i) {
        envp[w++] = (char *)extra_kvs[i];
    }
    envp[w] = NULL;
    return envp;
}

static int signal_pgroup_or_pid(pid_t pid, int sig) {
    if (kill(-pid, sig) == 0) return 0;
    if (errno == ESRCH) return kill(pid, sig);
    return -1;
}

static int run_script_bounded(char *const argv[], const char *const *extra_env,
                              char *out, size_t out_cap, int timeout_ms) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
    char **child_env = build_rpc_env(extra_env);
    if (!child_env) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        free(child_env);
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent_pid) _exit(127);
        (void)setpgid(0, 0);
        reset_child_signals();
        if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if (nullfd > 2) close(nullfd);
        }
        close_nonstd_fds();
        execve(argv[0], argv, child_env);
        _exit(127);
    }
    (void)setpgid(pid, pid);
    free(child_env);
    close(pfd[1]);
    (void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);

    size_t got = 0;
    int pipe_eof = 0;
    int64_t deadline = now_ms() + timeout_ms;
    int exited = 0, exit_code = 1;
    char discard[512];

    while (!g_stop && now_ms() < deadline) {
        int remain = (int)(deadline - now_ms());
        if (remain < 10) remain = 10;
        if (remain > 50) remain = 50;

        if (!pipe_eof) {
            struct pollfd poll_in = { .fd = pfd[0], .events = POLLIN };
            int pr = poll(&poll_in, 1, remain);
            if (pr > 0) {
                for (;;) {
                    ssize_t n;
                    if (out && out_cap > 0 && got + 1 < out_cap) {
                        n = read(pfd[0], out + got, out_cap - 1 - got);
                    } else {
                        n = read(pfd[0], discard, sizeof(discard));
                    }
                    if (n > 0) {
                        if (out && out_cap > 0 && got + 1 < out_cap) got += (size_t)n;
                    } else if (n == 0) {
                        pipe_eof = 1;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        if (errno != EAGAIN && errno != EWOULDBLOCK) pipe_eof = 1;
                        break;
                    }
                }
            }
        } else {
            usleep(10000);
        }

        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            exited = 1;
            exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            while (!pipe_eof) {
                ssize_t n = (out && out_cap > 0 && got + 1 < out_cap)
                    ? read(pfd[0], out + got, out_cap - 1 - got)
                    : read(pfd[0], discard, sizeof(discard));
                if (n > 0) {
                    if (out && out_cap > 0 && got + 1 < out_cap) got += (size_t)n;
                } else {
                    break;
                }
            }
            break;
        }
    }
    if (!exited) {
        (void)signal_pgroup_or_pid(pid, SIGTERM);
        int64_t term_dl = now_ms() + 120;
        while (now_ms() < term_dl) {
            if (waitpid(pid, NULL, WNOHANG) == pid) {
                exited = 1;
                break;
            }
            usleep(10000);
        }
        if (!exited) {
            (void)signal_pgroup_or_pid(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
        exited = 0;
    }
    close(pfd[0]);
    if (out && out_cap > 0) out[got] = '\0';
    return exited ? exit_code : -1;
}

/* Extract the LAST valid single-line JSON object from script stdout (matches account-mcp.sh / web_tool.c). */
static int normalize_rpc_json(char *buf, size_t cap) {
    char *last_start = NULL;
    size_t last_len = 0;
    char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char *line_end = p;
        while (*line_end && *line_end != '\n' && *line_end != '\r') line_end++;
        char saved = *line_end;
        *line_end = '\0';
        const char *end = json_skip_value(p, 0);
        if (end && *p == '{') {
            end = json_skip_ws(end);
            if (*end == '\0') {
                size_t n = (size_t)(line_end - p);
                if (n < cap) {
                    last_start = p;
                    last_len = n;
                }
            }
        }
        *line_end = saved;
        p = line_end;
    }
    if (last_start) {
        if (last_start != buf) memmove(buf, last_start, last_len);
        buf[last_len] = '\0';
        return 1;
    }
    return 0;
}

static void build_catalog_json(char *out, size_t cap) {
    size_t used = 0;
    out[0] = '\0';
    (void)buf_append_str(out, cap, &used, "{\"code\":0,\"builtin_tools_policy\":");
    (void)buf_append_json_str(out, cap, &used, g_builtin_tools_policy);
    char idle_kv[48];
    snprintf(idle_kv, sizeof(idle_kv), ",\"idle_seconds\":%d", g_idle_seconds);
    (void)buf_append_str(out, cap, &used, idle_kv);
    (void)buf_append_str(out, cap, &used, ",\"tools\":[");
    for (int i = 0; i < g_mcp_count; ++i) {
        const McpEntry *e = &g_mcp_entries[i];
        const char *kind_s = (e->kind == MCP_KIND_HOME) ? "home" :
                             (e->kind == MCP_KIND_MUSIC) ? "music" : "generic";
        size_t save = used;
        int ok = 1;
        if (i > 0) ok = ok && buf_append_str(out, cap, &used, ",");
        ok = ok && buf_append_str(out, cap, &used, "{\"kind\":");
        ok = ok && buf_append_json_str(out, cap, &used, kind_s);
        ok = ok && buf_append_str(out, cap, &used, ",\"name\":");
        ok = ok && buf_append_json_str(out, cap, &used, e->tool_name);
        ok = ok && buf_append_str(out, cap, &used, ",\"openai_name\":");
        ok = ok && buf_append_json_str(out, cap, &used, e->openai_name);
        ok = ok && buf_append_str(out, cap, &used, ",\"script\":");
        ok = ok && buf_append_json_str(out, cap, &used, e->script);
        ok = ok && buf_append_str(out, cap, &used, ",\"description\":");
        ok = ok && buf_append_json_str(out, cap, &used, e->description);
        ok = ok && buf_append_str(out, cap, &used, ",\"has_channel_words\":");
        ok = ok && buf_append_str(out, cap, &used, e->has_channel_words ? "1}" : "0}");
        if (!ok || used + 4 >= cap) {
            used = save;
            out[used] = '\0';
            break;
        }
    }
    (void)buf_append_str(out, cap, &used, "]}");
}

/* ---- Detached Async Task Pool (RPC + Volume + SayRepeat) ---- */
enum {
    ASYNC_TASK_RPC = 0,
    ASYNC_TASK_VOLUME = 1,
    ASYNC_TASK_SAY_REPEAT = 2,
};

typedef struct {
    int kind;
    uint32_t seq;
    int8_t vol_dir;
    char *text;
} AsyncTask;

static pthread_mutex_t g_rpc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rpc_cv;
static int g_rpc_active = 0;

static int is_bridge_busy(int64_t now) {
    if (is_playback_active()) return 1;
    pthread_mutex_lock(&g_play_mu);
    int play_busy = g_local_greeting_active || g_play_count > 0 ||
                    (g_post_greeting_mute_until_ms > 0 && now < g_post_greeting_mute_until_ms) ||
                    (g_playback_tail_until_ms > 0 && now < g_playback_tail_until_ms);
    pthread_mutex_unlock(&g_play_mu);
    if (play_busy) return 1;
    pthread_mutex_lock(&g_rpc_mu);
    int rpc_busy = (g_rpc_active > 0);
    pthread_mutex_unlock(&g_rpc_mu);
    return rpc_busy;
}

static void bridge_log_mcp_result(const char *desc, const char *resp_json) {
    char msg[256] = {0};
    int code = 0;
    (void)json_get_int(resp_json, "code", &code);
    if (!json_get_string(resp_json, "speech_message", msg, sizeof(msg)) || !msg[0]) {
        if (!json_get_string(resp_json, "query_message", msg, sizeof(msg)) || !msg[0]) {
            (void)json_get_string(resp_json, "message", msg, sizeof(msg));
        }
    }
    if (!msg[0] && code == 0) return;
    char line[512];
    if (msg[0]) {
        snprintf(line, sizeof(line), "%s → %s", desc, msg);
    } else {
        snprintf(line, sizeof(line), "%s（失败 code=%d）", desc, code);
    }
    bridge_dialog_log(code == 0 ? "工具" : "警告", line);
}

static void handle_rpc_request(const char *req_json, char *resp, size_t resp_cap) {
    char target[32] = {0};
    resp[0] = '\0';

    if (!json_get_string(req_json, "target", target, sizeof(target))) {
        snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"invalid rpc target\"}");
        return;
    }

    if (strcmp(target, "catalog") == 0 || strcmp(target, "list_tools") == 0) {
        build_catalog_json(resp, resp_cap);
        return;
    }

    if (strcmp(target, "mijia") == 0) {
        const McpEntry *home = find_mcp_by_kind(MCP_KIND_HOME);
        if (!home) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"%s\"}",
                     g_mcp_explicit ? "未在流式级联扩展中启用米家 MCP 脚本" : "音箱未安装 mijia_mcp.sh");
            return;
        }
        char action[64] = {0}, device[128] = {0}, cmd[256] = {0}, utt[256] = {0};
        (void)json_get_string(req_json, "action", action, sizeof(action));
        (void)json_get_string(req_json, "device", device, sizeof(device));
        if (!json_get_string(req_json, "value", cmd, sizeof(cmd)) || !cmd[0]) {
            (void)json_get_string(req_json, "command", cmd, sizeof(cmd));
        }
        (void)json_get_string(req_json, "utterance", utt, sizeof(utt));
        if (!action[0]) snprintf(action, sizeof(action), "native");
        if (!device[0]) snprintf(device, sizeof(device), "当前房间");
        if (!utt[0] && cmd[0]) snprintf(utt, sizeof(utt), "%s", cmd);
        if (strcmp(action, "native") == 0 && !cmd[0] && utt[0]) snprintf(cmd, sizeof(cmd), "%s", utt);
        if (strcmp(action, "native") == 0 && !cmd[0]) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"empty mijia command\"}");
            return;
        }
        char *argv[] = { "/bin/sh", (char *)home->path, "--home-mcp-action",
                         action, device, cmd, utt, NULL };
        const char *home_env[] = {
            "LX06_MCP_SESSION=1",
            home->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
            NULL
        };
        char log_desc[512];
        snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：米家控制（%s）", cmd[0] ? cmd : device);
        bridge_dialog_log("工具", log_desc);
        int rc = run_script_bounded(argv, home_env, resp, resp_cap, 15000);
        if (rc < 0 || !normalize_rpc_json(resp, resp_cap)) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"米家执行超时或返回无效\"}");
        }
        bridge_log_mcp_result("米家控制", resp);
        return;
    }

    if (strcmp(target, "volume") == 0) {
        const McpEntry *home = find_mcp_by_kind(MCP_KIND_HOME);
        if (!home) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"未启用米家音量控制脚本\"}");
            return;
        }
        char op[32] = {0}, val[32] = {0};
        if (!json_get_string(req_json, "operation", op, sizeof(op)) || !op[0]) {
            snprintf(op, sizeof(op), "get");
        }
        (void)json_get_string(req_json, "value", val, sizeof(val));
        char *argv[] = { "/bin/sh", (char *)home->path, "--home-mcp-volume", op, val, NULL };
        const char *home_env[] = {
            "LX06_MCP_SESSION=1",
            home->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
            NULL
        };
        char log_desc[128];
        snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：音量控制（%s %s）", op, val);
        bridge_dialog_log("工具", log_desc);
        int rc = run_script_bounded(argv, home_env, resp, resp_cap, 8000);
        if (rc < 0 || !normalize_rpc_json(resp, resp_cap)) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"音量调节超时或返回无效\"}");
        }
        bridge_log_mcp_result("音量控制", resp);
        return;
    }

    if (strcmp(target, "music") == 0) {
        const McpEntry *music = find_mcp_by_kind(MCP_KIND_MUSIC);
        if (!music) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"%s\"}",
                     g_mcp_explicit ? "未在流式级联扩展中启用音乐 MCP 脚本" : "音箱未安装 online_music_mcp.sh");
            return;
        }
        char action[32] = {0}, query[256] = {0};
        if (!json_get_string(req_json, "action", action, sizeof(action)) || !action[0]) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"empty music action\"}");
            return;
        }
        (void)json_get_string(req_json, "query", query, sizeof(query));
        int timeout_ms = 12000;
        if (strcmp(action, "play") == 0) timeout_ms = 36000;
        else if (strcmp(action, "next") == 0 ||
                 strcmp(action, "previous") == 0 ||
                 strcmp(action, "replay") == 0) timeout_ms = 22000;
        int skip_title = music->music_skip_title &&
                         (strcmp(action, "next") == 0 || strcmp(action, "previous") == 0);
        char *argv[] = { "/bin/sh", (char *)music->path, "--music-mcp", action, query, NULL };
        const char *music_env[] = {
            "LX06_MCP_SESSION=1",
            music->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
            "LX06_MCP_MUSIC_FINAL=1",
            skip_title ? "LX06_MCP_SKIP_TITLE=1" : "LX06_MCP_SKIP_TITLE=0",
            NULL
        };
        char log_desc[256];
        if (query[0]) snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：音乐控制（%s %s）", action, query);
        else snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：音乐控制（%s）", action);
        bridge_dialog_log("工具", log_desc);
        int rc = run_script_bounded(argv, music_env, resp, resp_cap, timeout_ms);
        if (rc < 0 || !normalize_rpc_json(resp, resp_cap)) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"音乐脚本执行超时或返回无效\"}");
        }
        bridge_log_mcp_result("音乐控制", resp);
        return;
    }

    if (strcmp(target, "mcp") == 0) {
        char tool[80] = {0};
        if (!json_get_string(req_json, "tool", tool, sizeof(tool)) || !tool[0]) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"missing mcp tool name\"}");
            return;
        }
        const McpEntry *entry = find_mcp_by_name(tool);
        if (!entry || entry->kind != MCP_KIND_GENERIC) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"未启用对应的 MCP 扩展脚本\"}");
            return;
        }
        char utt[256] = {0}, query[256] = {0}, args_buf[1024] = {0};
        int check_match = 0;
        (void)json_get_string(req_json, "utterance", utt, sizeof(utt));
        (void)json_get_string(req_json, "query", query, sizeof(query));
        (void)json_get_bool(req_json, "check_match", &check_match);

        if (check_match && entry->has_channel_words && utt[0]) {
            char m_out[64] = {0};
            char *m_argv[] = { "/bin/sh", (char *)entry->path, "--mcp-match", utt, NULL };
            const char *m_env[] = {
                "LX06_MCP_SESSION=1",
                entry->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
                NULL
            };
            int mrc = run_script_bounded(m_argv, m_env, m_out, sizeof(m_out), 3000);
            if (mrc != 0 || strcmp(m_out, "match\n") != 0) {
                snprintf(resp, resp_cap, "{\"code\":1,\"status\":\"unmatched\",\"message\":\"本轮原话未匹配本机 MCP 通道词\"}");
                return;
            }
        }

        int rc = -1;
        int is_story = (strcmp(entry->tool_name, "self.story.playback") == 0);
        int timeout_ms = is_story ? 36000 : 18000;
        const char *generic_env[] = {
            "LX06_MCP_SESSION=1",
            entry->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
            is_story ? "LX06_MCP_MUSIC_FINAL=1" : NULL,
            NULL
        };

        char log_desc[256];
        const char *qlog = query[0] ? query : utt;
        const char *tlabel = strcmp(entry->tool_name, "self.news.search") == 0 ? "网络搜索" :
                             strcmp(entry->tool_name, "self.story.playback") == 0 ? "儿童故事" :
                             entry->tool_name;
        if (qlog[0]) snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：%s（%s）", tlabel, qlog);
        else snprintf(log_desc, sizeof(log_desc), "正在调用 MCP：%s", tlabel);
        bridge_dialog_log("工具", log_desc);

        if (strcmp(entry->tool_name, "self.news.search") == 0 && (query[0] || utt[0])) {
            const char *q_arg = query[0] ? query : utt;
            char *argv[] = { "/bin/sh", (char *)entry->path, "--mcp-tool",
                             "self.news.search", (char *)q_arg, NULL };
            rc = run_script_bounded(argv, generic_env, resp, resp_cap, timeout_ms);
        } else {
            if (!json_get_raw_object(req_json, "args", args_buf, sizeof(args_buf))) {
                if (!json_get_string(req_json, "args_json", args_buf, sizeof(args_buf)) || !args_buf[0]) {
                    if (query[0] || utt[0]) {
                        size_t u = 0;
                        (void)buf_append_str(args_buf, sizeof(args_buf), &u, "{\"query\":");
                        (void)buf_append_json_str(args_buf, sizeof(args_buf), &u, query[0] ? query : utt);
                        (void)buf_append_str(args_buf, sizeof(args_buf), &u, "}");
                    } else {
                        snprintf(args_buf, sizeof(args_buf), "{}");
                    }
                }
            }
            char *argv[] = { "/bin/sh", (char *)entry->path, "--mcp-tool", args_buf, NULL };
            rc = run_script_bounded(argv, generic_env, resp, resp_cap, timeout_ms);
        }

        if (rc < 0 || !normalize_rpc_json(resp, resp_cap)) {
            snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"MCP 扩展脚本执行超时或返回无效\"}");
        }
        bridge_log_mcp_result(tlabel, resp);
        return;
    }

    snprintf(resp, resp_cap, "{\"code\":1,\"message\":\"unsupported rpc target\"}");
}

static void *async_task_thread_fn(void *arg) {
    AsyncTask *task = (AsyncTask *)arg;

    if (task->kind == ASYNC_TASK_RPC) {
        char resp[4096];
        handle_rpc_request(task->text ? task->text : "", resp, sizeof(resp));
        (void)send_frame(FT_LOCAL_RPC_RESP, resp, (uint32_t)strlen(resp), 0, task->seq, 0, 0);
    } else if (task->kind == ASYNC_TASK_VOLUME) {
        uint8_t ack_buf[5];
        int32_t vol = -1;
        uint8_t applied = 0;
        const McpEntry *home = find_mcp_by_kind(MCP_KIND_HOME);
        if (home && task->vol_dir != 0) {
            char step_s[8];
            snprintf(step_s, sizeof(step_s), "%d", task->vol_dir > 0 ? 15 : -15);
            char *argv[] = { "/bin/sh", (char *)home->path, "--home-mcp-volume", "adjust", step_s, NULL };
            const char *env[] = {
                "LX06_MCP_SESSION=1",
                home->xiaoai_reply_native ? "LX06_MCP_XIAOAI_REPLY=1" : "LX06_MCP_XIAOAI_REPLY=0",
                NULL
            };
            char out[1024] = {0};
            int rc = run_script_bounded(argv, env, out, sizeof(out), 5000);
            if (rc == 0 && normalize_rpc_json(out, sizeof(out))) {
                int code = 1;
                if (json_get_int(out, "code", &code) && code == 0) {
                    applied = 1;
                    int v = -1;
                    if (json_get_int(out, "volume", &v) && v >= 0 && v <= 100) {
                        vol = (int32_t)v;
                    }
                }
            }
        }
        ack_buf[0] = applied;
        memcpy(ack_buf + 1, &vol, sizeof(vol));
        (void)send_frame(FT_VOLUME_ACK, ack_buf, sizeof(ack_buf), 0, task->seq, 0, 0);
    } else if (task->kind == ASYNC_TASK_SAY_REPEAT) {
        uint8_t ok = 0;
        if (task->text && task->text[0] && access(g_ubus_bin, X_OK) == 0) {
            char payload[1024];
            size_t u = 0;
            if (buf_append_str(payload, sizeof(payload), &u, "{\"text\":") &&
                buf_append_json_str(payload, sizeof(payload), &u, task->text) &&
                buf_append_str(payload, sizeof(payload), &u, ",\"play\":1,\"save\":0}")) {
                char *argv[] = { (char *)g_ubus_bin, "-t", "3", "call",
                                 "mibrain", "text_to_speech", payload, NULL };
                int rc = run_script_bounded(argv, NULL, NULL, 0, 5000);
                if (rc == 0) ok = 1;
            }
        }
        (void)send_frame(FT_SAY_REPEAT_ACK, &ok, 1, 0, task->seq, 0, 0);
    }

    free(task->text);
    free(task);

    pthread_mutex_lock(&g_rpc_mu);
    if (g_rpc_active > 0) g_rpc_active--;
    if (g_rpc_active == 0) pthread_cond_broadcast(&g_rpc_cv);
    pthread_mutex_unlock(&g_rpc_mu);
    return NULL;
}

static int spawn_async_task(int kind, uint32_t seq, int8_t vol_dir, char *owned_text) {
    pthread_mutex_lock(&g_rpc_mu);
    int allow = (g_rpc_active < MAX_CONCURRENT_RPC);
    if (allow) g_rpc_active++;
    pthread_mutex_unlock(&g_rpc_mu);
    if (!allow) {
        free(owned_text);
        return 0;
    }

    AsyncTask *task = (AsyncTask *)malloc(sizeof(*task));
    if (!task) {
        pthread_mutex_lock(&g_rpc_mu);
        if (g_rpc_active > 0) g_rpc_active--;
        pthread_mutex_unlock(&g_rpc_mu);
        free(owned_text);
        return 0;
    }
    task->kind = kind;
    task->seq = seq;
    task->vol_dir = vol_dir;
    task->text = owned_text;

    pthread_t rth;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    long min_stack = PTHREAD_STACK_MIN;
    size_t stack_sz = 256u * 1024u;
    if (min_stack > 0 && stack_sz < (size_t)min_stack) {
        stack_sz = (size_t)min_stack;
    }
    (void)pthread_attr_setstacksize(&attr, stack_sz);
    int rc = pthread_create(&rth, &attr, async_task_thread_fn, task);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_lock(&g_rpc_mu);
        if (g_rpc_active > 0) g_rpc_active--;
        pthread_mutex_unlock(&g_rpc_mu);
        free(task->text);
        free(task);
        return 0;
    }
    return 1;
}

static int connect_ax5(const char *host, int port, int timeout_ms, int retry_refused) {
    char clean_host[64];
    while (*host == ' ' || *host == '\t' || *host == '\r' || *host == '\n') host++;
    size_t hlen = strlen(host);
    while (hlen > 0 && (host[hlen - 1] == ' ' || host[hlen - 1] == '\t' ||
                        host[hlen - 1] == '\r' || host[hlen - 1] == '\n')) {
        hlen--;
    }
    if (hlen == 0 || hlen >= sizeof(clean_host)) {
        errno = EINVAL;
        return -2;
    }
    memcpy(clean_host, host, hlen);
    clean_host[hlen] = '\0';

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, clean_host, &addr.sin_addr) != 1) {
        errno = EINVAL;
        return -2;
    }

    int retry_budget_ms = retry_refused ? (timeout_ms < 2000 ? timeout_ms : 2000) : 0;
    int64_t retry_deadline = now_ms() + retry_budget_ms;

    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
        int keep_idle = 15, keep_intvl = 5, keep_cnt = 3;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keep_intvl, sizeof(keep_intvl));
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keep_cnt, sizeof(keep_cnt));
#endif
        int sec = timeout_ms / 1000;
        int usec = (timeout_ms % 1000) * 1000;
        if (sec <= 0 && usec <= 0) sec = 3;
        struct timeval tv = { .tv_sec = sec, .tv_usec = usec };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        int saved_errno = errno;
        close(fd);
        if (retry_refused && saved_errno == ECONNREFUSED && !g_stop) {
            int64_t remain = retry_deadline - now_ms();
            if (remain > 0) {
                usleep((useconds_t)((remain > 250 ? 250 : remain) * 1000));
                continue;
            }
        }
        errno = saved_errno;
        return -1;
    }
}

int main(int argc, char **argv) {
    int check_only = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--check") == 0) check_only = 1;
    }

    long open_max = sysconf(_SC_OPEN_MAX);
    if (open_max > 0 && open_max <= 4096) {
        g_max_fd = (int)open_max;
    }

    const char *host = getenv("CS_AX5_HOST");
    if (!host || !*host) host = "192.168.31.1";
    const char *port_s = getenv("CS_AX5_PORT");
    int port = (port_s && *port_s) ? atoi(port_s) : 5100;
    if (port <= 0 || port > 65535) port = 5100;
    const char *token = getenv("CS_AX5_TOKEN");
    if (!token) token = "";
    const char *mic_fifo = getenv("CS_MIC_FIFO");
    const char *aplay_bin = getenv("CS_APLAY_BIN");
    if (aplay_bin && *aplay_bin) g_aplay_bin = aplay_bin;
    const char *alsa_dev = getenv("CS_ALSA_DEVICE");
    if (alsa_dev && *alsa_dev) g_alsa_device = alsa_dev;
    const char *apps_dir = getenv("CS_APPS_DIR");
    if (apps_dir && *apps_dir) g_apps_dir = apps_dir;
    const char *mijia_s = getenv("CS_MIJIA_SCRIPT");
    if (mijia_s && *mijia_s) g_mijia_script = mijia_s;
    const char *music_s = getenv("CS_MUSIC_SCRIPT");
    if (music_s && *music_s) g_music_script = music_s;
    const char *ubus_s = getenv("CS_UBUS_BIN");
    if (ubus_s && *ubus_s) g_ubus_bin = ubus_s;
    const char *gdir_s = getenv("CS_GREETING_DIR");
    if (gdir_s && *gdir_s) g_greeting_dir = gdir_s;

    const char *play_s = getenv("CS_PLAYBACK");
    if (play_s && strcmp(play_s, "0") == 0) g_playback_enabled = 0;

    const char *tail_s = getenv("CS_PLAYBACK_TAIL_MUTE_MS");
    if (tail_s && *tail_s) {
        int v = atoi(tail_s);
        if (v < 0) v = 0;
        if (v > 5000) v = 5000;
        g_tail_mute_ms = v;
    }

    const char *cto_s = getenv("CS_CONNECT_TIMEOUT_MS");
    if (cto_s && *cto_s) {
        int v = atoi(cto_s);
        if (v < 1000) v = 1000;
        if (v > 30000) v = 30000;
        g_connect_timeout_ms = v;
    }

    const char *idle_s = getenv("CS_IDLE_SECONDS");
    if (idle_s && *idle_s) {
        char *end = NULL;
        long v = strtol(idle_s, &end, 10);
        if (end && *end == '\0') {
            if (v < 0) v = 0;
            if (v > 3600) v = 3600;
            g_idle_seconds = (int)v;
        }
    }

    g_input_gain_q12 = db_to_q12(getenv("CS_INPUT_GAIN_DB"));

    const char *policy_s = getenv("CS_AX5_BUILTIN_TOOLS");
    if (policy_s && *policy_s) {
        if (strcmp(policy_s, "auto") == 0) g_builtin_tools_policy = "auto";
        else if (strcmp(policy_s, "lx06") == 0) g_builtin_tools_policy = "lx06";
        else if (strcmp(policy_s, "ax5") == 0) g_builtin_tools_policy = "ax5";
        else if (strcmp(policy_s, "both") == 0) g_builtin_tools_policy = "both";
    }

    init_monotonic_cond(&g_play_cv);
    init_monotonic_cond(&g_rpc_cv);

    signal(SIGPIPE, SIG_IGN);
    install_signal(SIGTERM, handle_stop_sig);
    install_signal(SIGINT, handle_stop_sig);
    install_signal(SIGUSR1, handle_stop_sig);
    install_signal(SIGUSR2, handle_barge_sig);

    int fd = connect_ax5(host, port, g_connect_timeout_ms, !check_only);
    if (fd == -2) {
        fprintf(stderr, "cascade-bridge: invalid AX5 IPv4 host '%s'\n", host);
        return check_only ? 3 : 22;
    }
    if (fd < 0) {
        fprintf(stderr, "cascade-bridge: connect %s:%d failed (%s)\n", host, port, strerror(errno));
        return check_only ? 1 : 23;
    }
    g_sock = fd;

    HelloPayload hello;
    memset(&hello, 0, sizeof(hello));
    hello.version = PROTO_VER;
    hello.up_channels = 1;
    hello.up_sample_rate = 16000;
    hello.down_sample_rate = 24000;
    hello.init_credits_bytes = DEFAULT_CREDITS_BYTES;
    hello.s32_shift = 13;
    hello.input_channel = -1;
    snprintf(hello.token, sizeof(hello.token), "%s", token);

    uint8_t hello_flags = check_only ? 0 : FLAG_EXTERNAL_WAKE;
    if (!send_frame(FT_HELLO, &hello, sizeof(hello), 0, 0, 0, hello_flags)) {
        fprintf(stderr, "cascade-bridge: send HELLO failed\n");
        close(fd);
        return check_only ? 1 : 23;
    }

    FrameHeader ack_hdr;
    uint8_t *ack_pl = NULL;
    if (read_frame(fd, &ack_hdr, &ack_pl, 4000) != RF_OK ||
        ack_hdr.type != FT_HELLO_ACK || !ack_pl ||
        ack_hdr.payload_len < sizeof(HelloAckPayload)) {
        fprintf(stderr, "cascade-bridge: invalid HELLO_ACK\n");
        free(ack_pl);
        close(fd);
        return check_only ? 1 : 23;
    }
    HelloAckPayload ack;
    memcpy(&ack, ack_pl, sizeof(ack));
    free(ack_pl);
    if (!ack.accepted) {
        fprintf(stderr, "cascade-bridge: AX5 rejected handshake (check token/allowed_client_ip)\n");
        close(fd);
        return check_only ? 2 : 21;
    }

    if (check_only) {
        close(fd);
        return 0;
    }
    if (!mic_fifo || !*mic_fifo) {
        fprintf(stderr, "cascade-bridge: CS_MIC_FIFO not set\n");
        close(fd);
        return 2;
    }

    load_mcp_registry();
    bridge_dialog_log("成功", "已连接 AX5 流式级联，可以开始说话");

    /* Load native cached wake greeting if configured & valid; suppress AX5 duplicate wake cue. */
    const char *greeting_text = getenv("MODEL_GREETING");
    if (load_local_greeting(greeting_text)) {
        int64_t now = now_ms();
        int64_t window = (int64_t)g_greeting_duration_ms + 1200;
        if (window > 4500) window = 4500;
        pthread_mutex_lock(&g_play_mu);
        g_local_greeting_active = 1;
        g_suppress_ax5_wake_cue = 1;
        g_suppress_deadline_ms = now + window;
        pthread_mutex_unlock(&g_play_mu);
        (void)lx06_dialog_light(LX06_LIGHT_SPEAKING);
    } else {
        (void)lx06_dialog_light(LX06_LIGHT_LISTENING);
    }

    pthread_t play_th, mic_th;
    MicArg mic_arg = { .fifo_path = mic_fifo };
    if (pthread_create(&play_th, NULL, play_thread_fn, NULL) != 0) {
        free(g_greeting_pcm);
        g_greeting_pcm = NULL;
        close(fd);
        return 1;
    }
    if (pthread_create(&mic_th, NULL, mic_thread_fn, &mic_arg) != 0) {
        g_stop = 1;
        pthread_cond_broadcast(&g_play_cv);
        pthread_join(play_th, NULL);
        close(fd);
        return 1;
    }

    int64_t last_rx_ms = now_ms();
    int64_t last_ping_ms = last_rx_ms;
    int64_t last_activity_ms = last_rx_ms;
    int64_t idle_ms = (g_idle_seconds > 0) ? (int64_t)g_idle_seconds * 1000LL : 0;
    int server_busy = 0;
    uint32_t ping_seq = 0;

    while (!g_stop) {
        int64_t loop_now = now_ms();
        if (server_busy || is_bridge_busy(loop_now)) {
            last_activity_ms = loop_now;
        } else if (idle_ms > 0 && (loop_now - last_activity_ms) >= idle_ms) {
            bridge_dialog_log("信息", "长时间未说话，自动退出流式级联对话");
            break;
        }

        FrameHeader hdr;
        uint8_t *pl = NULL;
        int rf = read_frame(fd, &hdr, &pl, 1000);
        if (rf == RF_TIMEOUT) {
            int64_t t = now_ms();
            if (t - last_rx_ms >= 30000) {
                fprintf(stderr, "cascade-bridge: AX5 server liveness timeout (>30s)\n");
                break;
            }
            if (t - last_rx_ms >= 9000 && t - last_ping_ms >= 9000) {
                last_ping_ms = t;
                if (!send_frame(FT_PING, NULL, 0, 0, ++ping_seq, 0, 0)) break;
            }
            continue;
        }
        if (rf != RF_OK) break;
        last_rx_ms = now_ms();

        switch (hdr.type) {
            case FT_AUDIO_DOWN: {
                last_activity_ms = last_rx_ms;
                if (!pl || hdr.payload_len == 0) {
                    free(pl);
                    break;
                }
                if (!g_playback_enabled) {
                    if (hdr.flags & FLAG_NOTIFY) {
                        send_chunk_ack(hdr.generation, hdr.seq, 0, hdr.payload_len);
                    }
                    free(pl);
                    break;
                }
                int64_t t_now = now_ms();
                pthread_mutex_lock(&g_play_mu);
                if (g_suppress_ax5_wake_cue) {
                    if (t_now < g_suppress_deadline_ms) {
                        pthread_mutex_unlock(&g_play_mu);
                        if (hdr.flags & FLAG_NOTIFY) {
                            send_chunk_ack(hdr.generation, hdr.seq, 0, hdr.payload_len);
                        }
                        free(pl);
                        break;
                    }
                    g_suppress_ax5_wake_cue = 0;
                }
                if (is_gen_stale_locked(hdr.generation)) {
                    pthread_mutex_unlock(&g_play_mu);
                    if (hdr.flags & FLAG_NOTIFY) {
                        send_chunk_ack(hdr.generation, hdr.seq, 1, hdr.payload_len);
                    }
                    free(pl);
                } else if (g_play_count >= PLAY_QUEUE_CAP) {
                    pthread_mutex_unlock(&g_play_mu);
                    if (hdr.flags & FLAG_NOTIFY) {
                        send_chunk_ack(hdr.generation, hdr.seq, 2, hdr.payload_len);
                    }
                    free(pl);
                } else {
                    if (hdr.generation > g_last_audio_gen) g_last_audio_gen = hdr.generation;
                    PlayItem *slot = &g_play_q[g_play_tail];
                    slot->is_drain = 0;
                    slot->notify = (hdr.flags & FLAG_NOTIFY) ? 1 : 0;
                    slot->data = pl;
                    slot->len = hdr.payload_len;
                    slot->generation = hdr.generation;
                    slot->seq = hdr.seq;
                    g_play_tail = (g_play_tail + 1) % PLAY_QUEUE_CAP;
                    g_play_count++;
                    pthread_cond_signal(&g_play_cv);
                    pthread_mutex_unlock(&g_play_mu);
                }
                break;
            }
            case FT_AUDIO_INTERRUPT:
                free(pl);
                last_activity_ms = last_rx_ms;
                play_interrupt(hdr.generation, 0);
                break;
            case FT_AUDIO_DRAIN: {
                free(pl);
                last_activity_ms = last_rx_ms;
                if (!g_playback_enabled) {
                    uint8_t ok = 1;
                    (void)send_frame(FT_DRAIN_ACK, &ok, 1, hdr.generation, hdr.seq, 0, 0);
                    break;
                }
                int64_t t_now = now_ms();
                pthread_mutex_lock(&g_play_mu);
                if (g_suppress_ax5_wake_cue && t_now < g_suppress_deadline_ms && g_play_count == 0) {
                    pthread_mutex_unlock(&g_play_mu);
                    uint8_t ok = 1;
                    (void)send_frame(FT_DRAIN_ACK, &ok, 1, hdr.generation, hdr.seq, 0, 0);
                    break;
                }
                if (is_gen_stale_locked(hdr.generation) || g_play_count >= PLAY_QUEUE_CAP) {
                    pthread_mutex_unlock(&g_play_mu);
                    uint8_t ok = 0;
                    (void)send_frame(FT_DRAIN_ACK, &ok, 1, hdr.generation, hdr.seq, 0, 0);
                } else {
                    PlayItem *slot = &g_play_q[g_play_tail];
                    slot->is_drain = 1;
                    slot->notify = 0;
                    slot->data = NULL;
                    slot->len = 0;
                    slot->generation = hdr.generation;
                    slot->seq = hdr.seq;
                    g_play_tail = (g_play_tail + 1) % PLAY_QUEUE_CAP;
                    g_play_count++;
                    pthread_cond_signal(&g_play_cv);
                    pthread_mutex_unlock(&g_play_mu);
                }
                break;
            }
            case FT_LED_CMD:
                if (pl && hdr.payload_len >= 1) {
                    uint8_t op = pl[0];
                    if (op == LED_OP_THINK || op == LED_OP_SPEAK) {
                        server_busy = 1;
                        last_activity_ms = last_rx_ms;
                        pthread_mutex_lock(&g_play_mu);
                        g_suppress_ax5_wake_cue = 0;
                        pthread_mutex_unlock(&g_play_mu);
                    } else if (op == LED_OP_LISTEN || op == LED_OP_OFF) {
                        if (server_busy) last_activity_ms = last_rx_ms;
                        server_busy = 0;
                    }
                    switch (op) {
                        case LED_OP_OFF: (void)lx06_dialog_light(LX06_LIGHT_END); break;
                        case LED_OP_LISTEN: {
                            pthread_mutex_lock(&g_play_mu);
                            int greeting_on = g_local_greeting_active;
                            pthread_mutex_unlock(&g_play_mu);
                            if (!greeting_on) (void)lx06_dialog_light(LX06_LIGHT_LISTENING);
                            break;
                        }
                        case LED_OP_THINK: (void)lx06_dialog_light(LX06_LIGHT_THINKING); break;
                        case LED_OP_SPEAK: (void)lx06_dialog_light(LX06_LIGHT_SPEAKING); break;
                        default: break;
                    }
                }
                free(pl);
                break;
            case FT_SESSION_END:
                free(pl);
                g_stop = 1;
                break;
            case FT_DIALOG_LOG:
                if (pl && hdr.payload_len > 0) {
                    char *sep = strchr((char *)pl, '\t');
                    if (sep && sep > (char *)pl) {
                        *sep = '\0';
                        if (strcmp((const char *)pl, "我说") == 0 ||
                            strcmp((const char *)pl, "工具") == 0 ||
                            strcmp((const char *)pl, "回复") == 0) {
                            last_activity_ms = last_rx_ms;
                        }
                        bridge_dialog_log((const char *)pl, sep + 1);
                    } else {
                        bridge_dialog_log("信息", (const char *)pl);
                    }
                }
                free(pl);
                break;
            case FT_LOCAL_RPC_REQ:
                if (pl && hdr.payload_len > 0) {
                    if (strstr((const char *)pl, "\"list_tools\"") == NULL &&
                        strstr((const char *)pl, "\"catalog\"") == NULL) {
                        last_activity_ms = last_rx_ms;
                    }
                    if (!spawn_async_task(ASYNC_TASK_RPC, hdr.seq, 0, (char *)pl)) {
                        const char *busy = "{\"code\":1,\"message\":\"too many concurrent rpc requests\"}";
                        (void)send_frame(FT_LOCAL_RPC_RESP, busy, (uint32_t)strlen(busy), 0, hdr.seq, 0, 0);
                    }
                } else {
                    free(pl);
                }
                break;
            case FT_PING:
                free(pl);
                (void)send_frame(FT_PONG, NULL, 0, 0, hdr.seq, 0, 0);
                break;
            case FT_PONG:
                free(pl);
                break;
            case FT_VOLUME_CMD: {
                last_activity_ms = last_rx_ms;
                int8_t dir = (pl && hdr.payload_len >= 1) ? (int8_t)pl[0] : 0;
                free(pl);
                if (dir == 0 || !find_mcp_by_kind(MCP_KIND_HOME) ||
                    !spawn_async_task(ASYNC_TASK_VOLUME, hdr.seq, dir, NULL)) {
                    uint8_t ack_buf[5];
                    int32_t vol = -1;
                    ack_buf[0] = 0;
                    memcpy(ack_buf + 1, &vol, sizeof(vol));
                    (void)send_frame(FT_VOLUME_ACK, ack_buf, sizeof(ack_buf), 0, hdr.seq, 0, 0);
                }
                break;
            }
            case FT_SAY_REPEAT: {
                last_activity_ms = last_rx_ms;
                if (!pl || hdr.payload_len == 0 || hdr.payload_len > 512 ||
                    !spawn_async_task(ASYNC_TASK_SAY_REPEAT, hdr.seq, 0, (char *)pl)) {
                    if (!pl || hdr.payload_len == 0 || hdr.payload_len > 512) free(pl);
                    uint8_t ok = 0;
                    (void)send_frame(FT_SAY_REPEAT_ACK, &ok, 1, 0, hdr.seq, 0, 0);
                }
                break;
            }
            case FT_MPHELPER_PAUSE:
                free(pl);
                break;
            default:
                free(pl);
                break;
        }
    }

    g_stop = 1;
    (void)lx06_dialog_light(LX06_LIGHT_END);

    /* Atomically invalidate g_sock before closing fd so detached RPC threads
     * never send to a closed or reused descriptor. */
    pthread_mutex_lock(&g_tx_mu);
    g_sock = -1;
    shutdown(fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_tx_mu);

    aplay_signal_stop();
    pthread_cond_broadcast(&g_play_cv);
    (void)pthread_kill(mic_th, SIGUSR1);
    pthread_join(mic_th, NULL);
    pthread_join(play_th, NULL);

    /* Wait briefly (within session-run's 400ms SIGKILL budget) for detached RPC
     * threads to abort and reap their process groups before exit. */
    pthread_mutex_lock(&g_rpc_mu);
    if (g_rpc_active > 0) {
        struct timespec ts = monotonic_deadline_ms(200);
        while (g_rpc_active > 0) {
            if (pthread_cond_timedwait(&g_rpc_cv, &g_rpc_mu, &ts) == ETIMEDOUT) break;
        }
    }
    pthread_mutex_unlock(&g_rpc_mu);

    close(fd);
    return 0;
}
