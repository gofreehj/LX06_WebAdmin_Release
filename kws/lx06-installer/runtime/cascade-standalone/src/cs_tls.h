#ifndef CS_TLS_H
#define CS_TLS_H

#include "cs_common.h"

/* Global TLS/zlib dynamic loader (OpenSSL 1.0.0 on LX06, OpenSSL 1.1/3.x on host). */
int cs_tls_global_init(const char *ca_file);
void cs_tls_global_cleanup(void);

/* Gzip decompression via dlopen("libz.so.1"). Returns 0 on success. */
int cs_gunzip(const uint8_t *in, size_t in_len, cs_buf *out);

/* Parsed URL */
typedef struct {
    int tls;
    char host[256];
    char port[8];
    char path[1024];
} cs_url;

int cs_parse_url(const char *url, int is_ws, cs_url *out);

/* Extra HTTP header key/value */
typedef struct {
    const char *name;
    const char *value;
} cs_header;

/* ---- WebSocket client (ws:// and wss://) ---- */
#define CS_WS_TEXT 1
#define CS_WS_BINARY 2
#define CS_WS_CLOSED 3
#define CS_WS_TIMEOUT 0

typedef struct {
    int fd;
    int tls;
    int connected;
    int http_status;
    int close_code;
    void *ssl;
    char host[256];
    char port[8];
    char path[1024];
    char err[192];
    /* Unread buffered bytes after HTTP upgrade */
    unsigned char *rx_buf;
    size_t rx_len;
    size_t rx_pos;
    size_t rx_cap;
} cs_ws;

int cs_ws_connect(cs_ws *ws, const char *url,
                  const cs_header *headers, size_t header_count,
                  int timeout_ms, volatile sig_atomic_t *cancel);
int cs_ws_send(cs_ws *ws, int opcode, const void *data, size_t len);
int cs_ws_send_binary(cs_ws *ws, const void *data, size_t len);
int cs_ws_send_text(cs_ws *ws, const char *text);
/* Returns CS_WS_TEXT/CS_WS_BINARY/CS_WS_CLOSED/CS_WS_TIMEOUT, or -1 on error. */
int cs_ws_recv(cs_ws *ws, cs_buf *out, int timeout_ms, volatile sig_atomic_t *cancel);
void cs_ws_close(cs_ws *ws);

/* ---- Streaming HTTP/HTTPS client (http:// and https://) ---- */
typedef int (*cs_http_chunk_cb)(const uint8_t *data, size_t len, void *ctx);

typedef struct {
    int status_code;
    int cancelled;
    char err[192];
} cs_http_result;

int cs_http_post_stream(const char *url,
                        const cs_header *headers, size_t header_count,
                        const char *content_type,
                        const void *body, size_t body_len,
                        int timeout_ms,
                        volatile sig_atomic_t *cancel,
                        cs_http_chunk_cb on_chunk, void *cb_ctx,
                        cs_http_result *res);

int cs_http_get_probe(const char *url,
                      const cs_header *headers, size_t header_count,
                      int timeout_ms,
                      volatile sig_atomic_t *cancel,
                      cs_http_result *res);

#endif /* CS_TLS_H */
