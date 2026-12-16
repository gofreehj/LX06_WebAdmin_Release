#define _GNU_SOURCE
#include "cs_tls.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ---- OpenSSL dynamic ABI bridge (supports 1.0.0 on LX06 and 1.1/3.x on host) ---- */
#define CS_SSL_VERIFY_PEER 1
#define CS_SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define CS_TLSEXT_NAMETYPE_HOST_NAME 0
#define CS_SSL_ERROR_WANT_READ 2
#define CS_SSL_ERROR_WANT_WRITE 3
#define CS_X509_V_OK 0
#define CS_NID_subject_alt_name 85
#define CS_NID_commonName 13
#define CS_GEN_DNS 2
#define CS_GEN_IPADD 7

typedef struct {
    int type;
    union {
        void *ptr;
        void *dNSName;
        void *iPAddress;
    } d;
} cs_general_name;

typedef struct {
    void *dl_ssl;
    void *dl_crypto;
    int ok;
    void *ctx;
    int is_v10;

    /* libssl */
    int (*SSL_library_init)(void);
    void (*SSL_load_error_strings)(void);
    const void *(*TLS_client_method)(void);
    const void *(*TLSv1_2_client_method)(void);
    const void *(*SSLv23_client_method)(void);
    void *(*SSL_CTX_new)(const void *meth);
    void (*SSL_CTX_free)(void *ctx);
    void (*SSL_CTX_set_verify)(void *ctx, int mode, void *cb);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx);
    int (*SSL_CTX_load_verify_locations)(void *ctx, const char *cafile, const char *capath);
    void *(*SSL_new)(void *ctx);
    void (*SSL_free)(void *ssl);
    int (*SSL_set_fd)(void *ssl, int fd);
    void (*SSL_set_connect_state)(void *ssl);
    long (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_connect)(void *ssl);
    int (*SSL_read)(void *ssl, void *buf, int num);
    int (*SSL_write)(void *ssl, const void *buf, int num);
    int (*SSL_get_error)(const void *ssl, int ret);
    int (*SSL_pending)(const void *ssl);
    int (*SSL_shutdown)(void *ssl);
    long (*SSL_get_verify_result)(const void *ssl);
    void *(*SSL_get_peer_cert)(const void *ssl);

    /* libcrypto */
    void (*OPENSSL_add_all_algorithms_noconf)(void);
    void (*ERR_clear_error)(void);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long e, char *buf, size_t len);
    void (*X509_free)(void *x);
    void *(*X509_get_ext_d2i)(void *x, int nid, int *crit, int *idx);
    void *(*X509_get_subject_name)(void *x);
    int (*X509_NAME_get_text_by_NID)(void *name, int nid, char *buf, int len);
    int (*sk_num)(const void *st);
    void *(*sk_value)(const void *st, int i);
    void (*GENERAL_NAMES_free)(void *gn);
    int (*ASN1_STRING_length)(const void *x);
    const unsigned char *(*ASN1_STRING_data_fn)(const void *x);
    unsigned char *(*SHA1_fn)(const unsigned char *d, size_t n, unsigned char *md);
} cs_ssl_api;

static cs_ssl_api g_ssl;
static pthread_mutex_t g_ssl_mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- zlib dynamic ABI bridge ---- */
typedef struct {
    const unsigned char *next_in;
    unsigned int avail_in;
    unsigned long total_in;
    unsigned char *next_out;
    unsigned int avail_out;
    unsigned long total_out;
    const char *msg;
    void *state;
    void *zalloc;
    void *zfree;
    void *opaque;
    int data_type;
    unsigned long adler;
    unsigned long reserved;
} cs_z_stream;

typedef struct {
    void *dl;
    int ok;
    int (*inflateInit2_)(cs_z_stream *strm, int windowBits, const char *version, int stream_size);
    int (*inflate)(cs_z_stream *strm, int flush);
    int (*inflateEnd)(cs_z_stream *strm);
    const char *(*zlibVersion)(void);
} cs_zlib_api;

static cs_zlib_api g_zlib;

static void *dlopen_any(const char *const *names, int flags) {
    for (size_t i = 0; names[i]; ++i) {
        void *h = dlopen(names[i], flags);
        if (h) return h;
    }
    return NULL;
}

static void load_zlib_locked(void) {
    if (g_zlib.ok) return;
    static const char *const z_names[] = {
        "libz.so.1", "/usr/lib/libz.so.1", "/lib/libz.so.1", "libz.so", NULL
    };
    g_zlib.dl = dlopen_any(z_names, RTLD_LAZY | RTLD_LOCAL);
    if (!g_zlib.dl) return;
    *(void **)(&g_zlib.inflateInit2_) = dlsym(g_zlib.dl, "inflateInit2_");
    *(void **)(&g_zlib.inflate) = dlsym(g_zlib.dl, "inflate");
    *(void **)(&g_zlib.inflateEnd) = dlsym(g_zlib.dl, "inflateEnd");
    *(void **)(&g_zlib.zlibVersion) = dlsym(g_zlib.dl, "zlibVersion");
    if (g_zlib.inflateInit2_ && g_zlib.inflate && g_zlib.inflateEnd && g_zlib.zlibVersion) {
        g_zlib.ok = 1;
    }
}

int cs_tls_global_init(const char *ca_file) {
    pthread_mutex_lock(&g_ssl_mu);
    load_zlib_locked();
    if (g_ssl.ok) {
        pthread_mutex_unlock(&g_ssl_mu);
        return 0;
    }

    static const char *const crypto_names[] = {
        "/usr/lib/libcrypto.so.1.0.0", "libcrypto.so.1.0.0",
        "libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so", NULL
    };
    static const char *const ssl_names[] = {
        "/usr/lib/libssl.so.1.0.0", "libssl.so.1.0.0",
        "libssl.so.3", "libssl.so.1.1", "libssl.so", NULL
    };

    g_ssl.dl_crypto = dlopen_any(crypto_names, RTLD_LAZY | RTLD_GLOBAL);
    g_ssl.dl_ssl = dlopen_any(ssl_names, RTLD_LAZY | RTLD_LOCAL);
    if (!g_ssl.dl_crypto || !g_ssl.dl_ssl) {
        cs_log("dlopen libssl/libcrypto failed: %s", dlerror());
        pthread_mutex_unlock(&g_ssl_mu);
        return -1;
    }

#define LSSL(f) *(void **)(&g_ssl.f) = dlsym(g_ssl.dl_ssl, #f)
#define LCRY(f) *(void **)(&g_ssl.f) = dlsym(g_ssl.dl_crypto, #f)
    LSSL(SSL_library_init);
    LSSL(SSL_load_error_strings);
    LSSL(TLS_client_method);
    LSSL(TLSv1_2_client_method);
    LSSL(SSLv23_client_method);
    LSSL(SSL_CTX_new);
    LSSL(SSL_CTX_free);
    LSSL(SSL_CTX_set_verify);
    LSSL(SSL_CTX_set_default_verify_paths);
    LSSL(SSL_CTX_load_verify_locations);
    LSSL(SSL_new);
    LSSL(SSL_free);
    LSSL(SSL_set_fd);
    LSSL(SSL_set_connect_state);
    LSSL(SSL_ctrl);
    LSSL(SSL_connect);
    LSSL(SSL_read);
    LSSL(SSL_write);
    LSSL(SSL_get_error);
    LSSL(SSL_pending);
    LSSL(SSL_shutdown);
    LSSL(SSL_get_verify_result);

    *(void **)(&g_ssl.SSL_get_peer_cert) = dlsym(g_ssl.dl_ssl, "SSL_get1_peer_certificate");
    if (!g_ssl.SSL_get_peer_cert) {
        *(void **)(&g_ssl.SSL_get_peer_cert) = dlsym(g_ssl.dl_ssl, "SSL_get_peer_certificate");
    }

    LCRY(OPENSSL_add_all_algorithms_noconf);
    LCRY(ERR_clear_error);
    LCRY(ERR_get_error);
    LCRY(ERR_error_string_n);
    LCRY(X509_free);
    LCRY(X509_get_ext_d2i);
    LCRY(X509_get_subject_name);
    LCRY(X509_NAME_get_text_by_NID);
    LCRY(GENERAL_NAMES_free);
    LCRY(ASN1_STRING_length);
    *(void **)(&g_ssl.SHA1_fn) = dlsym(g_ssl.dl_crypto, "SHA1");

    *(void **)(&g_ssl.sk_num) = dlsym(g_ssl.dl_crypto, "OPENSSL_sk_num");
    if (!g_ssl.sk_num) *(void **)(&g_ssl.sk_num) = dlsym(g_ssl.dl_crypto, "sk_num");
    *(void **)(&g_ssl.sk_value) = dlsym(g_ssl.dl_crypto, "OPENSSL_sk_value");
    if (!g_ssl.sk_value) *(void **)(&g_ssl.sk_value) = dlsym(g_ssl.dl_crypto, "sk_value");

    *(void **)(&g_ssl.ASN1_STRING_data_fn) = dlsym(g_ssl.dl_crypto, "ASN1_STRING_get0_data");
    if (!g_ssl.ASN1_STRING_data_fn) {
        *(void **)(&g_ssl.ASN1_STRING_data_fn) = dlsym(g_ssl.dl_crypto, "ASN1_STRING_data");
    }
#undef LSSL
#undef LCRY

    if (!g_ssl.SSL_CTX_new || !g_ssl.SSL_new || !g_ssl.SSL_connect ||
        !g_ssl.SSL_read || !g_ssl.SSL_write || !g_ssl.SSL_free ||
        !g_ssl.SSL_set_fd || !g_ssl.SSL_get_error || !g_ssl.SSL_get_peer_cert ||
        !g_ssl.X509_free || !g_ssl.sk_num || !g_ssl.sk_value ||
        !g_ssl.ASN1_STRING_data_fn || !g_ssl.SHA1_fn) {
        cs_log("missing required OpenSSL symbols");
        pthread_mutex_unlock(&g_ssl_mu);
        return -1;
    }

    if (!g_ssl.TLS_client_method && g_ssl.SSL_library_init) {
        g_ssl.is_v10 = 1;
        g_ssl.SSL_library_init();
        if (g_ssl.SSL_load_error_strings) g_ssl.SSL_load_error_strings();
        if (g_ssl.OPENSSL_add_all_algorithms_noconf) g_ssl.OPENSSL_add_all_algorithms_noconf();
    }

    const void *meth = g_ssl.TLS_client_method ? g_ssl.TLS_client_method()
                     : g_ssl.TLSv1_2_client_method ? g_ssl.TLSv1_2_client_method()
                     : g_ssl.SSLv23_client_method ? g_ssl.SSLv23_client_method()
                     : NULL;
    if (!meth) {
        pthread_mutex_unlock(&g_ssl_mu);
        return -1;
    }

    g_ssl.ctx = g_ssl.SSL_CTX_new(meth);
    if (!g_ssl.ctx) {
        pthread_mutex_unlock(&g_ssl_mu);
        return -1;
    }

    g_ssl.SSL_CTX_set_verify(g_ssl.ctx, CS_SSL_VERIFY_PEER, NULL);
    int loaded = 0;
    if (ca_file && *ca_file) {
        loaded = g_ssl.SSL_CTX_load_verify_locations(g_ssl.ctx, ca_file, NULL);
    } else {
        if (g_ssl.SSL_CTX_set_default_verify_paths(g_ssl.ctx) == 1) loaded = 1;
        /* Always also try standard bundle paths (default_verify_paths can return 1 even when empty). */
        static const char *const ca_paths[] = {
            "/etc/ssl/certs/ca-certificates.crt",
            "/etc/ssl/cert.pem",
            "/data/lx06/ca-certificates.crt",
            NULL
        };
        for (size_t i = 0; ca_paths[i]; ++i) {
            if (access(ca_paths[i], R_OK) == 0 &&
                g_ssl.SSL_CTX_load_verify_locations(g_ssl.ctx, ca_paths[i], NULL) == 1) {
                loaded = 1;
                break;
            }
        }
    }
    if (loaded != 1) {
        cs_log("warning: could not load CA trust store; TLS peer verify may fail");
    }

    g_ssl.ok = 1;
    pthread_mutex_unlock(&g_ssl_mu);
    return 0;
}

void cs_tls_global_cleanup(void) {
    pthread_mutex_lock(&g_ssl_mu);
    if (g_ssl.ctx && g_ssl.SSL_CTX_free) {
        g_ssl.SSL_CTX_free(g_ssl.ctx);
        g_ssl.ctx = NULL;
    }
    g_ssl.ok = 0;
    pthread_mutex_unlock(&g_ssl_mu);
}

int cs_gunzip(const uint8_t *in, size_t in_len, cs_buf *out) {
    if (!in || in_len == 0 || !out) return -1;
    pthread_mutex_lock(&g_ssl_mu);
    load_zlib_locked();
    int zok = g_zlib.ok;
    pthread_mutex_unlock(&g_ssl_mu);
    if (!zok) return -1;

    cs_z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (g_zlib.inflateInit2_(&zs, 16 + 15, g_zlib.zlibVersion(), (int)sizeof(zs)) != 0) {
        return -1;
    }
    zs.next_in = in;
    zs.avail_in = (unsigned int)in_len;

    cs_buf_clear(out);
    unsigned char tmp[4096];
    int ret = 0;
    while (ret == 0) {
        zs.next_out = tmp;
        zs.avail_out = sizeof(tmp);
        ret = g_zlib.inflate(&zs, 0);
        size_t got = sizeof(tmp) - zs.avail_out;
        if (got > 0) {
            if (out->len + got > 2u * 1024u * 1024u || cs_buf_append(out, tmp, got) != 0) {
                g_zlib.inflateEnd(&zs);
                return -1;
            }
        }
    }
    g_zlib.inflateEnd(&zs);
    return (ret == 1) ? 0 : -1; /* Z_STREAM_END == 1 */
}

/* ---- URL parser ---- */
int cs_parse_url(const char *url, int is_ws, cs_url *out) {
    if (!url || !out) return -1;
    memset(out, 0, sizeof(*out));
    const char *authority = NULL;
    if (is_ws) {
        if (strncmp(url, "wss://", 6) == 0) {
            out->tls = 1;
            authority = url + 6;
        } else if (strncmp(url, "ws://", 5) == 0) {
            out->tls = 0;
            authority = url + 5;
        } else {
            return -1;
        }
    } else {
        if (strncmp(url, "https://", 8) == 0) {
            out->tls = 1;
            authority = url + 8;
        } else if (strncmp(url, "http://", 7) == 0) {
            out->tls = 0;
            authority = url + 7;
        } else {
            return -1;
        }
    }

    const char *end = strpbrk(authority, "/?#");
    if (!end) end = authority + strlen(authority);
    size_t alen = (size_t)(end - authority);
    if (alen == 0 || alen >= 300) return -1;
    char auth[300];
    memcpy(auth, authority, alen);
    auth[alen] = '\0';
    if (strchr(auth, '@')) return -1;

    char *port = NULL;
    if (auth[0] == '[') {
        char *close = strchr(auth, ']');
        if (!close) return -1;
        *close = '\0';
        if (strlen(auth + 1) >= sizeof(out->host)) return -1;
        strcpy(out->host, auth + 1);
        if (close[1] == ':') port = close + 2;
        else if (close[1] != '\0') return -1;
    } else {
        char *colon = strrchr(auth, ':');
        if (colon && strchr(auth, ':') == colon) {
            *colon = '\0';
            port = colon + 1;
        }
        if (strlen(auth) >= sizeof(out->host)) return -1;
        strcpy(out->host, auth);
    }
    if (!out->host[0]) return -1;
    const char *def_port = out->tls ? "443" : "80";
    if (port) {
        if (!*port || strlen(port) >= sizeof(out->port)) return -1;
        for (const char *p = port; *p; ++p) {
            if (*p < '0' || *p > '9') return -1;
        }
        strcpy(out->port, port);
    } else {
        strcpy(out->port, def_port);
    }

    if (*end == '#') return -1;
    if (*end == '?') {
        if (snprintf(out->path, sizeof(out->path), "/%s", end) >= (int)sizeof(out->path)) return -1;
    } else if (*end) {
        if (strlen(end) >= sizeof(out->path)) return -1;
        strcpy(out->path, end);
    } else {
        strcpy(out->path, "/");
    }
    return 0;
}

/* ---- Cert hostname verification ---- */
static int dns_match(const char *pattern, const char *host) {
    if (!pattern || !host) return 0;
    if (pattern[0] == '*' && pattern[1] == '.') {
        const char *dot = strchr(host, '.');
        return dot && dot != host && strcasecmp(dot + 1, pattern + 2) == 0;
    }
    return strcasecmp(pattern, host) == 0;
}

static int verify_cert_host(void *cert, const char *host) {
    unsigned char ip[16];
    int ip_len = (inet_pton(AF_INET, host, ip) == 1) ? 4 :
                 (inet_pton(AF_INET6, host, ip) == 1) ? 16 : 0;
    int found_san = 0, matched = 0;
    void *sans = g_ssl.X509_get_ext_d2i(cert, CS_NID_subject_alt_name, NULL, NULL);
    if (sans) {
        int count = g_ssl.sk_num(sans);
        for (int i = 0; i < count; ++i) {
            const cs_general_name *gn = (const cs_general_name *)g_ssl.sk_value(sans, i);
            if (!gn) continue;
            if (ip_len && gn->type == CS_GEN_IPADD && gn->d.iPAddress) {
                if (g_ssl.ASN1_STRING_length(gn->d.iPAddress) == ip_len &&
                    memcmp(g_ssl.ASN1_STRING_data_fn(gn->d.iPAddress), ip, (size_t)ip_len) == 0) {
                    matched = 1;
                }
            } else if (!ip_len && gn->type == CS_GEN_DNS && gn->d.dNSName) {
                int n = g_ssl.ASN1_STRING_length(gn->d.dNSName);
                const unsigned char *data = g_ssl.ASN1_STRING_data_fn(gn->d.dNSName);
                if (n > 0 && n < 256 && data && !memchr(data, 0, (size_t)n)) {
                    char name[256];
                    memcpy(name, data, (size_t)n);
                    name[n] = '\0';
                    found_san = 1;
                    if (dns_match(name, host)) matched = 1;
                }
            }
        }
        g_ssl.GENERAL_NAMES_free(sans);
    }
    if (matched) return 1;
    if (found_san || ip_len) return 0;
    void *subject = g_ssl.X509_get_subject_name(cert);
    if (!subject) return 0;
    char cn[256];
    int n = g_ssl.X509_NAME_get_text_by_NID(subject, CS_NID_commonName, cn, sizeof(cn));
    if (n <= 0 || n >= (int)sizeof(cn)) return 0;
    cn[n] = '\0';
    return dns_match(cn, host);
}

/* ---- Non-blocking interruptible TCP + TLS connection ---- */
static int wait_fd(int fd, short events, int64_t deadline, volatile sig_atomic_t *cancel) {
    while (!cancel || !*cancel) {
        int64_t left = deadline - cs_now_ms();
        if (left <= 0) return 0;
        struct pollfd p;
        p.fd = fd;
        p.events = events;
        p.revents = 0;
        int slice = (left > 100) ? 100 : (int)left;
        int rc = poll(&p, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc > 0) {
            if (p.revents & POLLNVAL) return -1;
            if (p.revents & (events | POLLHUP | POLLERR)) return 1;
        }
    }
    return -2; /* cancelled */
}

static int tcp_connect_nb(const char *host, const char *port, int timeout_ms,
                          volatile sig_atomic_t *cancel) {
    struct addrinfo hints, *list = NULL, *it = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &list) != 0) return -1;

    int64_t deadline = cs_now_ms() + timeout_ms;
    int fd = -1;
    /* Prefer IPv4 first (avoids IPv6 PPPoE MTU/blackhole timeouts on LAN routers),
     * then fall back to IPv6 / other families if no IPv4 candidate connects. */
    for (int pass = 0; pass < 2 && fd < 0; ++pass) {
        for (it = list; it; it = it->ai_next) {
            if (pass == 0 && it->ai_family != AF_INET) continue;
            if (pass == 1 && it->ai_family == AF_INET) continue;
            if (cancel && *cancel) break;
            int64_t now = cs_now_ms();
            if (now >= deadline) break;
            int64_t try_dl = deadline;
            if (it->ai_next && try_dl - now > 3000) try_dl = now + 3000;
            fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
            if (fd < 0) continue;
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

            int rc = connect(fd, it->ai_addr, it->ai_addrlen);
            if (rc == 0) break;
            if (errno == EINPROGRESS) {
                int w = wait_fd(fd, POLLOUT, try_dl, cancel);
                if (w == 1) {
                    int so_err = 0;
                    socklen_t slen = sizeof(so_err);
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                        break;
                    }
                }
            }
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(list);
    return fd;
}

static void *tls_handshake_nb(int fd, const char *host, int timeout_ms,
                              volatile sig_atomic_t *cancel, char *err, size_t err_cap) {
    if (!g_ssl.ok && cs_tls_global_init(NULL) != 0) {
        snprintf(err, err_cap, "TLS init failed");
        return NULL;
    }
    void *ssl = g_ssl.SSL_new(g_ssl.ctx);
    if (!ssl) {
        snprintf(err, err_cap, "SSL_new failed");
        return NULL;
    }
    if (g_ssl.SSL_set_fd(ssl, fd) != 1) {
        snprintf(err, err_cap, "SSL_set_fd failed");
        g_ssl.SSL_free(ssl);
        return NULL;
    }
    if (g_ssl.SSL_set_connect_state) {
        g_ssl.SSL_set_connect_state(ssl);
    }
    if (g_ssl.SSL_ctrl) {
        g_ssl.SSL_ctrl(ssl, CS_SSL_CTRL_SET_TLSEXT_HOSTNAME,
                       CS_TLSEXT_NAMETYPE_HOST_NAME, (void *)host);
    }

    int64_t deadline = cs_now_ms() + timeout_ms;
    while (!cancel || !*cancel) {
        if (g_ssl.ERR_clear_error) g_ssl.ERR_clear_error();
        int rc = g_ssl.SSL_connect(ssl);
        if (rc == 1) break;
        int e = g_ssl.SSL_get_error(ssl, rc);
        if (e == CS_SSL_ERROR_WANT_READ || e == CS_SSL_ERROR_WANT_WRITE) {
            short want = (e == CS_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            int w = wait_fd(fd, want, deadline, cancel);
            if (w == 1) continue;
            if (w == -2) {
                snprintf(err, err_cap, "cancelled");
            } else {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                (void)getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
                snprintf(err, err_cap, "TLS handshake %s (want=%c so=%d)",
                         w == 0 ? "timeout" : "poll_err",
                         want == POLLIN ? 'R' : 'W', so_err);
            }
            g_ssl.SSL_free(ssl);
            return NULL;
        }
        unsigned long oerr = g_ssl.ERR_get_error ? g_ssl.ERR_get_error() : 0;
        if (oerr && g_ssl.ERR_error_string_n) {
            char obuf[160];
            g_ssl.ERR_error_string_n(oerr, obuf, sizeof(obuf));
            snprintf(err, err_cap, "TLS error(%d): %s", e, obuf);
        } else {
            snprintf(err, err_cap, "TLS handshake error (%d, errno=%d)", e, errno);
        }
        g_ssl.SSL_free(ssl);
        return NULL;
    }
    if (cancel && *cancel) {
        snprintf(err, err_cap, "cancelled");
        g_ssl.SSL_free(ssl);
        return NULL;
    }

    long vr = g_ssl.SSL_get_verify_result(ssl);
    if (vr != CS_X509_V_OK) {
        snprintf(err, err_cap, "TLS peer cert verify failed (vr=%ld)", vr);
        g_ssl.SSL_free(ssl);
        return NULL;
    }
    void *cert = g_ssl.SSL_get_peer_cert(ssl);
    int host_ok = cert && verify_cert_host(cert, host);
    if (cert) g_ssl.X509_free(cert);
    if (!host_ok) {
        snprintf(err, err_cap, "TLS hostname mismatch");
        g_ssl.SSL_free(ssl);
        return NULL;
    }
    return ssl;
}

static int io_write_all(int fd, void *ssl, const void *data, size_t len,
                        int timeout_ms, volatile sig_atomic_t *cancel) {
    const unsigned char *p = (const unsigned char *)data;
    int64_t deadline = cs_now_ms() + timeout_ms;
    while (len > 0) {
        if (cancel && *cancel) return -2;
        if (ssl) {
            int chunk = (len > 16384u) ? 16384 : (int)len;
            if (g_ssl.ERR_clear_error) g_ssl.ERR_clear_error();
            int n = g_ssl.SSL_write(ssl, p, chunk);
            if (n > 0) {
                p += n;
                len -= (size_t)n;
                continue;
            }
            int e = g_ssl.SSL_get_error(ssl, n);
            if (e == CS_SSL_ERROR_WANT_READ || e == CS_SSL_ERROR_WANT_WRITE) {
                int w = wait_fd(fd, (e == CS_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT, deadline, cancel);
                if (w == 1) continue;
                return w == -2 ? -2 : -1;
            }
            return -1;
        } else {
            ssize_t n = send(fd, p, len, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) {
                p += n;
                len -= (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                int w = wait_fd(fd, POLLOUT, deadline, cancel);
                if (w == 1) continue;
                return w == -2 ? -2 : -1;
            }
            return -1;
        }
    }
    return 0;
}

/* Returns >0 bytes read, 0 on EOF, -1 on error, -2 on cancel, -3 on timeout */
static int io_read_some(int fd, void *ssl, void *buf, size_t cap,
                        int64_t deadline, volatile sig_atomic_t *cancel) {
    while (1) {
        if (cancel && *cancel) return -2;
        if (ssl) {
            if (g_ssl.ERR_clear_error) g_ssl.ERR_clear_error();
            int n = g_ssl.SSL_read(ssl, buf, (int)(cap > 16384u ? 16384u : cap));
            if (n > 0) return n;
            int e = g_ssl.SSL_get_error(ssl, n);
            if (e == CS_SSL_ERROR_WANT_READ || e == CS_SSL_ERROR_WANT_WRITE) {
                int w = wait_fd(fd, (e == CS_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT, deadline, cancel);
                if (w == 1) continue;
                if (w == 0) return -3;
                return w == -2 ? -2 : -1;
            }
            return (n == 0) ? 0 : -1;
        } else {
            ssize_t n = recv(fd, buf, cap, MSG_DONTWAIT);
            if (n > 0) return (int)n;
            if (n == 0) return 0;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int w = wait_fd(fd, POLLIN, deadline, cancel);
                if (w == 1) continue;
                if (w == 0) return -3;
                return w == -2 ? -2 : -1;
            }
            return -1;
        }
    }
}

/* ---- Base64 encode for WebSocket handshake ---- */
static void b64_encode(const unsigned char *in, size_t len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < len) ? ((uint32_t)in[i + 1] << 8) : 0u) |
                     ((i + 2 < len) ? (uint32_t)in[i + 2] : 0u);
        out[j++] = tbl[(v >> 18) & 63u];
        out[j++] = tbl[(v >> 12) & 63u];
        out[j++] = (i + 1 < len) ? tbl[(v >> 6) & 63u] : '=';
        out[j++] = (i + 2 < len) ? tbl[v & 63u] : '=';
    }
    out[j] = '\0';
}

/* ---- WebSocket implementation ---- */
/* Returns:
 *   0  on reading all `need` bytes
 *  -2  on cancel
 *  -3  on clean timeout before any byte was read (got == 0)
 *  -4  on clean peer EOF before any byte was read (got == 0)
 *  -1  on error (mid-frame timeout/EOF, socket/TLS error, OOM); sets ws->err
 */
static int ws_read_exact(cs_ws *ws, unsigned char *dst, size_t need,
                         int64_t first_deadline, int64_t cont_deadline,
                         volatile sig_atomic_t *cancel) {
    size_t got = 0;
    while (got < need) {
        if (ws->rx_pos < ws->rx_len) {
            size_t avail = ws->rx_len - ws->rx_pos;
            size_t take = (avail < (need - got)) ? avail : (need - got);
            memcpy(dst + got, ws->rx_buf + ws->rx_pos, take);
            ws->rx_pos += take;
            if (ws->rx_pos == ws->rx_len) ws->rx_pos = ws->rx_len = 0;
            got += take;
            continue;
        }
        int64_t dl = (got == 0) ? first_deadline : cont_deadline;
        unsigned char tmp[4096];
        int n = io_read_some(ws->fd, ws->ssl, tmp, sizeof(tmp), dl, cancel);
        if (n <= 0) {
            if (n == -2) {
                snprintf(ws->err, sizeof(ws->err), "cancelled");
                return -2;
            }
            if (got == 0 && n == -3) return -3; /* clean timeout before frame start */
            if (got == 0 && n == 0) return -4;  /* clean peer EOF at frame boundary */
            if (n == -3) {
                snprintf(ws->err, sizeof(ws->err), "frame timeout (%zu/%zuB)", got, need);
            } else if (n == 0) {
                snprintf(ws->err, sizeof(ws->err), "eof mid-frame (%zu/%zuB)", got, need);
            } else {
                snprintf(ws->err, sizeof(ws->err), "socket/tls read err (errno=%d)", errno);
            }
            return -1;
        }
        size_t take = ((size_t)n < (need - got)) ? (size_t)n : (need - got);
        memcpy(dst + got, tmp, take);
        got += take;
        if (take < (size_t)n) {
            size_t rem = (size_t)n - take;
            if (rem > ws->rx_cap) {
                unsigned char *nb = (unsigned char *)realloc(ws->rx_buf, rem);
                if (!nb) {
                    snprintf(ws->err, sizeof(ws->err), "rx buf oom");
                    return -1;
                }
                ws->rx_buf = nb;
                ws->rx_cap = rem;
            }
            memcpy(ws->rx_buf, tmp + take, rem);
            ws->rx_pos = 0;
            ws->rx_len = rem;
        }
    }
    return 0;
}

int cs_ws_connect(cs_ws *ws, const char *url,
                  const cs_header *headers, size_t header_count,
                  int timeout_ms, volatile sig_atomic_t *cancel) {
    memset(ws, 0, sizeof(*ws));
    ws->fd = -1;

    cs_url u;
    if (cs_parse_url(url, 1, &u) != 0) {
        snprintf(ws->err, sizeof(ws->err), "invalid ws url");
        return -1;
    }
    strcpy(ws->host, u.host);
    strcpy(ws->port, u.port);
    strcpy(ws->path, u.path);
    ws->tls = u.tls;

    ws->fd = tcp_connect_nb(u.host, u.port, timeout_ms, cancel);
    if (ws->fd < 0) {
        snprintf(ws->err, sizeof(ws->err), "tcp connect failed");
        return -1;
    }

    if (ws->tls) {
        ws->ssl = tls_handshake_nb(ws->fd, u.host, timeout_ms, cancel, ws->err, sizeof(ws->err));
        if (!ws->ssl) {
            cs_ws_close(ws);
            return -1;
        }
    }

    /* Random 16-byte Sec-WebSocket-Key */
    unsigned char rnd[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(rnd, 1, sizeof(rnd), f) != sizeof(rnd)) memset(rnd, 0x42, sizeof(rnd));
        fclose(f);
    } else {
        memset(rnd, 0x42, sizeof(rnd));
    }
    char key_b64[32];
    b64_encode(rnd, sizeof(rnd), key_b64);

    cs_buf req;
    cs_buf_init(&req);
    int default_port = (ws->tls && strcmp(ws->port, "443") == 0) ||
                       (!ws->tls && strcmp(ws->port, "80") == 0);
    cs_buf_printf(&req,
                  "GET %s HTTP/1.1\r\n"
                  "Host: %s%s%s\r\n"
                  "Upgrade: websocket\r\n"
                  "Connection: Upgrade\r\n"
                  "Sec-WebSocket-Key: %s\r\n"
                  "Sec-WebSocket-Version: 13\r\n",
                  ws->path, ws->host, default_port ? "" : ":", default_port ? "" : ws->port, key_b64);
    for (size_t i = 0; i < header_count; ++i) {
        if (headers[i].name && headers[i].value && headers[i].value[0]) {
            cs_buf_printf(&req, "%s: %s\r\n", headers[i].name, headers[i].value);
        }
    }
    cs_buf_puts(&req, "\r\n");

    int wrc = req.oom ? -1 : io_write_all(ws->fd, ws->ssl, req.data, req.len, timeout_ms, cancel);
    cs_buf_free(&req);
    if (wrc != 0) {
        snprintf(ws->err, sizeof(ws->err), "ws upgrade write failed");
        cs_ws_close(ws);
        return -1;
    }

    /* Read HTTP 101 response headers (may include trailing WS frame bytes) */
    cs_buf resp;
    cs_buf_init(&resp);
    int64_t deadline = cs_now_ms() + timeout_ms;
    char *hdr_end = NULL;
    while (!hdr_end) {
        unsigned char tmp[2048];
        int n = io_read_some(ws->fd, ws->ssl, tmp, sizeof(tmp), deadline, cancel);
        if (n <= 0) {
            snprintf(ws->err, sizeof(ws->err), "ws upgrade read failed");
            cs_buf_free(&resp);
            cs_ws_close(ws);
            return -1;
        }
        if (resp.len + (size_t)n > 16384u || cs_buf_append(&resp, tmp, (size_t)n) != 0) {
            snprintf(ws->err, sizeof(ws->err), "ws upgrade header too large");
            cs_buf_free(&resp);
            cs_ws_close(ws);
            return -1;
        }
        hdr_end = strstr(resp.data, "\r\n\r\n");
    }

    int status = 0;
    if (sscanf(resp.data, "HTTP/%*d.%*d %d", &status) != 1) status = 0;
    ws->http_status = status;
    if (status != 101) {
        snprintf(ws->err, sizeof(ws->err), "ws upgrade HTTP=%d", status);
        cs_buf_free(&resp);
        cs_ws_close(ws);
        return -1;
    }

    /* Save any bytes read past \r\n\r\n into ws->rx_buf */
    size_t hdr_len = (size_t)((hdr_end + 4) - resp.data);
    if (resp.len > hdr_len) {
        size_t rem = resp.len - hdr_len;
        ws->rx_buf = (unsigned char *)malloc(rem);
        if (ws->rx_buf) {
            memcpy(ws->rx_buf, resp.data + hdr_len, rem);
            ws->rx_len = rem;
            ws->rx_cap = rem;
            ws->rx_pos = 0;
        }
    }
    cs_buf_free(&resp);
    ws->connected = 1;
    return 0;
}

int cs_ws_send(cs_ws *ws, int opcode, const void *data, size_t len) {
    if (!ws || !ws->connected || ws->fd < 0) return -1;
    unsigned char hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (unsigned char)(0x80u | ((unsigned)opcode & 0x0Fu));
    if (len < 126u) {
        hdr[hlen++] = (unsigned char)(0x80u | len);
    } else if (len <= 0xFFFFu) {
        hdr[hlen++] = 0x80u | 126u;
        hdr[hlen++] = (unsigned char)((len >> 8) & 0xFFu);
        hdr[hlen++] = (unsigned char)(len & 0xFFu);
    } else {
        hdr[hlen++] = 0x80u | 127u;
        uint64_t v = (uint64_t)len;
        for (int i = 7; i >= 0; --i) hdr[hlen++] = (unsigned char)((v >> (i * 8)) & 0xFFu);
    }
    uint32_t m = (uint32_t)(cs_now_ms() ^ (uintptr_t)ws ^ (uint32_t)len);
    unsigned char mask[4] = {
        (unsigned char)(m & 0xFFu), (unsigned char)((m >> 8) & 0xFFu),
        (unsigned char)((m >> 16) & 0xFFu), (unsigned char)((m >> 24) & 0xFFu)
    };
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    unsigned char *frame = (unsigned char *)malloc(hlen + len);
    if (!frame) return -1;
    memcpy(frame, hdr, hlen);
    const unsigned char *src = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i) {
        frame[hlen + i] = src[i] ^ mask[i & 3u];
    }
    int rc = io_write_all(ws->fd, ws->ssl, frame, hlen + len, 10000, NULL);
    free(frame);
    return rc == 0 ? 0 : -1;
}

int cs_ws_send_binary(cs_ws *ws, const void *data, size_t len) {
    return cs_ws_send(ws, 0x2, data, len);
}

int cs_ws_send_text(cs_ws *ws, const char *text) {
    return cs_ws_send(ws, 0x1, text, text ? strlen(text) : 0);
}

int cs_ws_recv(cs_ws *ws, cs_buf *out, int timeout_ms, volatile sig_atomic_t *cancel) {
    if (!ws || !ws->connected || !out) return -1;
    cs_buf_clear(out);
    ws->err[0] = '\0';
    int64_t now = cs_now_ms();
    int64_t poll_dl = now + timeout_ms;
    int64_t frame_ms = (timeout_ms > 10000) ? timeout_ms : 10000;
    int msg_type = 0;

    while (1) {
        int64_t frame_dl = cs_now_ms() + frame_ms;
        int64_t first_dl = (msg_type == 0) ? poll_dl : frame_dl;

        unsigned char h[2];
        int rc = ws_read_exact(ws, h, 2, first_dl, frame_dl, cancel);
        if (rc == -3) {
            if (msg_type == 0) return CS_WS_TIMEOUT;
            snprintf(ws->err, sizeof(ws->err), "fragment timeout");
            return -1;
        }
        if (rc == -4) {
            ws->connected = 0;
            if (msg_type == 0) return CS_WS_CLOSED;
            snprintf(ws->err, sizeof(ws->err), "eof mid-fragment");
            return -1;
        }
        if (rc != 0) return -1;

        /* Once a WS frame header has arrived, give the full frame body generous time
         * (independent of short poll_dl such as 30ms/40ms). */
        frame_dl = cs_now_ms() + frame_ms;

        int fin = (h[0] & 0x80u) != 0;
        int opcode = h[0] & 0x0Fu;
        int masked = (h[1] & 0x80u) != 0;
        uint64_t plen = h[1] & 0x7Fu;

        if (plen == 126u) {
            unsigned char e[2];
            if (ws_read_exact(ws, e, 2, frame_dl, frame_dl, cancel) != 0) return -1;
            plen = ((uint64_t)e[0] << 8) | e[1];
        } else if (plen == 127u) {
            unsigned char e[8];
            if (ws_read_exact(ws, e, 8, frame_dl, frame_dl, cancel) != 0) return -1;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | e[i];
        }
        if (plen > 2u * 1024u * 1024u) {
            snprintf(ws->err, sizeof(ws->err), "payload too large (%lluB)", (unsigned long long)plen);
            return -1;
        }

        unsigned char mask[4] = {0, 0, 0, 0};
        if (masked && ws_read_exact(ws, mask, 4, frame_dl, frame_dl, cancel) != 0) return -1;

        unsigned char *payload = NULL;
        if (plen > 0) {
            payload = (unsigned char *)malloc((size_t)plen);
            if (!payload) {
                snprintf(ws->err, sizeof(ws->err), "payload oom");
                return -1;
            }
            if (ws_read_exact(ws, payload, (size_t)plen, frame_dl, frame_dl, cancel) != 0) {
                free(payload);
                return -1;
            }
            if (masked) {
                for (size_t i = 0; i < (size_t)plen; ++i) payload[i] ^= mask[i & 3u];
            }
        }

        if (opcode == 0x8) { /* Close */
            if (plen >= 2 && payload) {
                ws->close_code = ((int)payload[0] << 8) | payload[1];
            }
            free(payload);
            ws->connected = 0;
            return CS_WS_CLOSED;
        }
        if (opcode == 0x9) { /* Ping -> Pong */
            (void)cs_ws_send(ws, 0xA, payload, (size_t)plen);
            free(payload);
            poll_dl = cs_now_ms() + timeout_ms;
            continue;
        }
        if (opcode == 0xA) { /* Pong */
            free(payload);
            poll_dl = cs_now_ms() + timeout_ms;
            continue;
        }
        if (opcode == 0x1 || opcode == 0x2) {
            msg_type = (opcode == 0x1) ? CS_WS_TEXT : CS_WS_BINARY;
        }
        if (plen > 0 && payload) {
            if (cs_buf_append(out, payload, (size_t)plen) != 0) {
                free(payload);
                snprintf(ws->err, sizeof(ws->err), "out buf oom");
                return -1;
            }
        }
        free(payload);
        if (fin && msg_type != 0) return msg_type;
    }
}

void cs_ws_close(cs_ws *ws) {
    if (!ws) return;
    if (ws->ssl) {
        if (g_ssl.SSL_shutdown) g_ssl.SSL_shutdown(ws->ssl);
        if (g_ssl.SSL_free) g_ssl.SSL_free(ws->ssl);
        ws->ssl = NULL;
    }
    if (ws->fd >= 0) {
        close(ws->fd);
        ws->fd = -1;
    }
    free(ws->rx_buf);
    ws->rx_buf = NULL;
    ws->rx_len = ws->rx_pos = ws->rx_cap = 0;
    ws->connected = 0;
}

/* ---- Streaming HTTP/HTTPS POST & GET ---- */
static int find_header_value(const char *headers, const char *name, char *out, size_t cap) {
    size_t nlen = strlen(name);
    const char *p = strstr(headers, "\r\n");
    if (!p) return -1;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        if ((size_t)(eol - p) > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) ++v;
            size_t vl = (size_t)(eol - v);
            while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) --vl;
            if (vl >= cap) vl = cap - 1;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return 0;
        }
        p = eol + 2;
    }
    return -1;
}

static int http_request_common(const char *method,
                               const char *url,
                               const cs_header *headers, size_t header_count,
                               const char *content_type,
                               const void *body, size_t body_len,
                               int timeout_ms,
                               volatile sig_atomic_t *cancel,
                               cs_http_chunk_cb on_chunk, void *cb_ctx,
                               cs_http_result *res) {
    memset(res, 0, sizeof(*res));
    cs_url u;
    if (cs_parse_url(url, 0, &u) != 0) {
        snprintf(res->err, sizeof(res->err), "invalid http url");
        return -1;
    }

    int fd = tcp_connect_nb(u.host, u.port, timeout_ms, cancel);
    if (fd < 0) {
        if (cancel && *cancel) res->cancelled = 1;
        snprintf(res->err, sizeof(res->err), "tcp connect failed");
        return -1;
    }

    void *ssl = NULL;
    if (u.tls) {
        ssl = tls_handshake_nb(fd, u.host, timeout_ms, cancel, res->err, sizeof(res->err));
        if (!ssl) {
            if (cancel && *cancel) res->cancelled = 1;
            close(fd);
            return -1;
        }
    }

    cs_buf req;
    cs_buf_init(&req);
    int def_port = (u.tls && strcmp(u.port, "443") == 0) ||
                   (!u.tls && strcmp(u.port, "80") == 0);
    cs_buf_printf(&req,
                  "%s %s HTTP/1.1\r\n"
                  "Host: %s%s%s\r\n"
                  "User-Agent: lx06-cascade/1.0\r\n"
                  "Accept-Encoding: identity\r\n"
                  "Connection: close\r\n",
                  method, u.path, u.host, def_port ? "" : ":", def_port ? "" : u.port);
    if (content_type && *content_type) {
        cs_buf_printf(&req, "Content-Type: %s\r\n", content_type);
    }
    if (body && body_len > 0) {
        cs_buf_printf(&req, "Content-Length: %zu\r\n", body_len);
    } else if (strcmp(method, "POST") == 0) {
        cs_buf_puts(&req, "Content-Length: 0\r\n");
    }
    for (size_t i = 0; i < header_count; ++i) {
        if (headers[i].name && headers[i].value && headers[i].value[0]) {
            cs_buf_printf(&req, "%s: %s\r\n", headers[i].name, headers[i].value);
        }
    }
    cs_buf_puts(&req, "\r\n");

    int rc = req.oom ? -1 : io_write_all(fd, ssl, req.data, req.len, timeout_ms, cancel);
    cs_buf_free(&req);
    if (rc == 0 && body && body_len > 0) {
        rc = io_write_all(fd, ssl, body, body_len, timeout_ms, cancel);
    }
    if (rc != 0) {
        if (rc == -2 || (cancel && *cancel)) res->cancelled = 1;
        snprintf(res->err, sizeof(res->err), "http write failed");
        goto fail;
    }

    /* Read response headers */
    int64_t deadline = cs_now_ms() + timeout_ms;
    cs_buf hbuf;
    cs_buf_init(&hbuf);
    char *hend = NULL;
    while (!hend) {
        unsigned char tmp[4096];
        int n = io_read_some(fd, ssl, tmp, sizeof(tmp), deadline, cancel);
        if (n <= 0) {
            if (n == -2 || (cancel && *cancel)) res->cancelled = 1;
            snprintf(res->err, sizeof(res->err), n == -3 ? "http header timeout" : "http header eof");
            cs_buf_free(&hbuf);
            goto fail;
        }
        if (hbuf.len + (size_t)n > 32768u || cs_buf_append(&hbuf, tmp, (size_t)n) != 0) {
            snprintf(res->err, sizeof(res->err), "http header too large");
            cs_buf_free(&hbuf);
            goto fail;
        }
        hend = strstr(hbuf.data, "\r\n\r\n");
    }

    if (sscanf(hbuf.data, "HTTP/%*d.%*d %d", &res->status_code) != 1) {
        res->status_code = 0;
    }

    size_t hdr_bytes = (size_t)((hend + 4) - hbuf.data);
    char hdr_only[8192];
    size_t copy_h = hdr_bytes < sizeof(hdr_only) - 1 ? hdr_bytes : sizeof(hdr_only) - 1;
    memcpy(hdr_only, hbuf.data, copy_h);
    hdr_only[copy_h] = '\0';

    int is_chunked = 0;
    char te[64];
    if (find_header_value(hdr_only, "Transfer-Encoding", te, sizeof(te)) == 0 &&
        strcasestr(te, "chunked")) {
        is_chunked = 1;
    }
    int64_t content_len = -1;
    char cl[64];
    if (!is_chunked && find_header_value(hdr_only, "Content-Length", cl, sizeof(cl)) == 0) {
        content_len = strtoll(cl, NULL, 10);
    }

    /* Stream body */
    cs_buf pending;
    cs_buf_init(&pending);
    if (hbuf.len > hdr_bytes) {
        cs_buf_append(&pending, hbuf.data + hdr_bytes, hbuf.len - hdr_bytes);
    }
    cs_buf_free(&hbuf);

    int ok = 1;
    if (is_chunked) {
        size_t pos = 0;
        int done = 0;
        while (!done) {
            /* Need chunk-size line ending with \r\n */
            char *crlf = NULL;
            while (1) {
                if (pos < pending.len) {
                    crlf = strstr(pending.data + pos, "\r\n");
                    if (crlf) break;
                }
                unsigned char tmp[4096];
                int n = io_read_some(fd, ssl, tmp, sizeof(tmp), cs_now_ms() + timeout_ms, cancel);
                if (n <= 0) {
                    if (n == -2 || (cancel && *cancel)) res->cancelled = 1;
                    ok = 0;
                    done = 1;
                    break;
                }
                if (pos > 0) {
                    memmove(pending.data, pending.data + pos, pending.len - pos);
                    pending.len -= pos;
                    pending.data[pending.len] = '\0';
                    pos = 0;
                }
                if (cs_buf_append(&pending, tmp, (size_t)n) != 0) {
                    ok = 0;
                    done = 1;
                    break;
                }
            }
            if (done) break;

            char *endp = NULL;
            unsigned long csize = strtoul(pending.data + pos, &endp, 16);
            pos = (size_t)((crlf + 2) - pending.data);
            if (csize == 0) {
                done = 1;
                break;
            }
            if (csize > 8u * 1024u * 1024u) {
                ok = 0;
                break;
            }

            size_t rem = (size_t)csize;
            while (rem > 0) {
                if (pos < pending.len) {
                    size_t avail = pending.len - pos;
                    size_t take = avail < rem ? avail : rem;
                    if (on_chunk && on_chunk((const uint8_t *)(pending.data + pos), take, cb_ctx) != 0) {
                        done = 1;
                        break;
                    }
                    pos += take;
                    rem -= take;
                    continue;
                }
                pos = 0;
                cs_buf_clear(&pending);
                unsigned char tmp[4096];
                int n = io_read_some(fd, ssl, tmp, sizeof(tmp), cs_now_ms() + timeout_ms, cancel);
                if (n <= 0) {
                    if (n == -2 || (cancel && *cancel)) res->cancelled = 1;
                    ok = 0;
                    done = 1;
                    break;
                }
                if (cs_buf_append(&pending, tmp, (size_t)n) != 0) {
                    ok = 0;
                    done = 1;
                    break;
                }
            }
            if (done) break;

            /* Consume trailing \r\n after chunk */
            while (pending.len - pos < 2) {
                if (pos > 0) {
                    memmove(pending.data, pending.data + pos, pending.len - pos);
                    pending.len -= pos;
                    pending.data[pending.len] = '\0';
                    pos = 0;
                }
                unsigned char tmp[256];
                int n = io_read_some(fd, ssl, tmp, sizeof(tmp), cs_now_ms() + timeout_ms, cancel);
                if (n <= 0) {
                    ok = 0;
                    done = 1;
                    break;
                }
                if (cs_buf_append(&pending, tmp, (size_t)n) != 0) {
                    ok = 0;
                    done = 1;
                    break;
                }
            }
            if (!done) pos += 2;
        }
    } else {
        int64_t received = 0;
        if (pending.len > 0) {
            size_t take = pending.len;
            if (content_len >= 0 && (int64_t)take > content_len) take = (size_t)content_len;
            received += (int64_t)take;
            if (on_chunk && on_chunk((const uint8_t *)pending.data, take, cb_ctx) != 0) {
                content_len = received; /* stop cleanly */
            }
        }
        while (content_len < 0 || received < content_len) {
            unsigned char tmp[4096];
            int n = io_read_some(fd, ssl, tmp, sizeof(tmp), cs_now_ms() + timeout_ms, cancel);
            if (n == 0) break;
            if (n < 0) {
                if (n == -2 || (cancel && *cancel)) res->cancelled = 1;
                ok = 0;
                break;
            }
            size_t take = (size_t)n;
            if (content_len >= 0 && received + (int64_t)take > content_len) {
                take = (size_t)(content_len - received);
            }
            received += (int64_t)take;
            if (on_chunk && on_chunk(tmp, take, cb_ctx) != 0) break;
        }
    }
    cs_buf_free(&pending);

    if (ssl) {
        if (g_ssl.SSL_shutdown) g_ssl.SSL_shutdown(ssl);
        if (g_ssl.SSL_free) g_ssl.SSL_free(ssl);
    }
    close(fd);
    return ok ? 0 : -1;

fail:
    if (ssl) {
        if (g_ssl.SSL_free) g_ssl.SSL_free(ssl);
    }
    close(fd);
    return -1;
}

int cs_http_post_stream(const char *url,
                        const cs_header *headers, size_t header_count,
                        const char *content_type,
                        const void *body, size_t body_len,
                        int timeout_ms,
                        volatile sig_atomic_t *cancel,
                        cs_http_chunk_cb on_chunk, void *cb_ctx,
                        cs_http_result *res) {
    return http_request_common("POST", url, headers, header_count, content_type,
                               body, body_len, timeout_ms, cancel, on_chunk, cb_ctx, res);
}

int cs_http_get_probe(const char *url,
                      const cs_header *headers, size_t header_count,
                      int timeout_ms,
                      volatile sig_atomic_t *cancel,
                      cs_http_result *res) {
    return http_request_common("GET", url, headers, header_count, NULL,
                               NULL, 0, timeout_ms, cancel, NULL, NULL, res);
}
