#define _GNU_SOURCE
#include "opus/opus.h"

#include <dlfcn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef OpusEncoder *(*fn_opus_encoder_create)(opus_int32, int, int, int *);
typedef int (*fn_opus_encoder_ctl)(OpusEncoder *, int, ...);
typedef opus_int32 (*fn_opus_encode)(OpusEncoder *, const opus_int16 *, int, unsigned char *, opus_int32);
typedef void (*fn_opus_encoder_destroy)(OpusEncoder *);

static int g_opus_inited = 0;
static int g_opus_stub = 0;
static fn_opus_encoder_create p_create = NULL;
static fn_opus_encoder_ctl p_ctl = NULL;
static fn_opus_encode p_encode = NULL;
static fn_opus_encoder_destroy p_destroy = NULL;

static int opus_ensure_loaded(void) {
    if (g_opus_inited) return (p_create || g_opus_stub) ? 0 : -1;
    g_opus_inited = 1;

    static const char *const kLibs[] = {
        "libopus.so.0", "libopus.so.0.6.1", "libopus.so", NULL
    };
    void *h = NULL;
    for (int i = 0; kLibs[i]; ++i) {
        h = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (h) break;
    }
    if (h) {
        p_create = (fn_opus_encoder_create)dlsym(h, "opus_encoder_create");
        p_ctl = (fn_opus_encoder_ctl)dlsym(h, "opus_encoder_ctl");
        p_encode = (fn_opus_encode)dlsym(h, "opus_encode");
        p_destroy = (fn_opus_encoder_destroy)dlsym(h, "opus_encoder_destroy");
        if (p_create && p_ctl && p_encode && p_destroy) return 0;
        p_create = NULL;
        p_ctl = NULL;
        p_encode = NULL;
        p_destroy = NULL;
    }
    const char *stub = getenv("CS_ALLOW_OPUS_STUB");
    if (stub && strcmp(stub, "1") == 0) {
        g_opus_stub = 1;
        return 0;
    }
    return -1;
}

OpusEncoder *opus_encoder_create(opus_int32 Fs, int channels, int application, int *error) {
    if (opus_ensure_loaded() != 0) {
        if (error) *error = -1;
        return NULL;
    }
    if (p_create) return p_create(Fs, channels, application, error);
    if (error) *error = OPUS_OK;
    return (OpusEncoder *)calloc(1, 16);
}

int opus_encoder_ctl(OpusEncoder *st, int request, ...) {
    if (!st) return -1;
    if (!p_ctl) return OPUS_OK;
    va_list ap;
    va_start(ap, request);
    int rc = OPUS_OK;
    if (request == OPUS_RESET_STATE) {
        rc = p_ctl(st, request);
    } else {
        opus_int32 arg = va_arg(ap, opus_int32);
        rc = p_ctl(st, request, arg);
    }
    va_end(ap);
    return rc;
}

opus_int32 opus_encode(OpusEncoder *st, const opus_int16 *pcm, int frame_size,
                       unsigned char *data, opus_int32 max_data_bytes) {
    if (!st || !pcm || !data || max_data_bytes < 4) return -1;
    if (p_encode) return p_encode(st, pcm, frame_size, data, max_data_bytes);
    /* Test-only stub frame when CS_ALLOW_OPUS_STUB=1 and libopus is absent on host */
    data[0] = 0x08;
    data[1] = (unsigned char)(pcm[0] & 0xFF);
    data[2] = (unsigned char)((pcm[0] >> 8) & 0xFF);
    data[3] = (unsigned char)(frame_size & 0xFF);
    return 4;
}

void opus_encoder_destroy(OpusEncoder *st) {
    if (!st) return;
    if (p_destroy) {
        p_destroy(st);
        return;
    }
    free(st);
}
