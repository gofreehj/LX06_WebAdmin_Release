#ifndef CS_LOCAL_OPUS_H
#define CS_LOCAL_OPUS_H

#include <stdint.h>

typedef int32_t opus_int32;
typedef int16_t opus_int16;
typedef struct OpusEncoder OpusEncoder;

#define OPUS_OK 0
#define OPUS_APPLICATION_VOIP 2048
#define OPUS_SET_BITRATE_REQUEST 4002
#define OPUS_SET_COMPLEXITY_REQUEST 4010
#define OPUS_RESET_STATE 4028

#define OPUS_SET_BITRATE(x) OPUS_SET_BITRATE_REQUEST, (opus_int32)(x)
#define OPUS_SET_COMPLEXITY(x) OPUS_SET_COMPLEXITY_REQUEST, (opus_int32)(x)

OpusEncoder *opus_encoder_create(opus_int32 Fs, int channels, int application, int *error);
int opus_encoder_ctl(OpusEncoder *st, int request, ...);
opus_int32 opus_encode(OpusEncoder *st, const opus_int16 *pcm, int frame_size,
                       unsigned char *data, opus_int32 max_data_bytes);
void opus_encoder_destroy(OpusEncoder *st);

#endif /* CS_LOCAL_OPUS_H */
