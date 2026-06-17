#include "usm_mpeg.h"

#include <stdint.h>
#include <string.h>

enum {
    MPEG_PICTURE_START     = 0x00,
    MPEG_SEQUENCE_HEADER   = 0xb3,
    MPEG_EXTENSION_START   = 0xb5,
    MPEG_SEQUENCE_END      = 0xb7,
    MPEG_GOP_START         = 0xb8,
    MPEG_PICTURE_CODING_I  = 1,
    MPEG_PICTURE_CODING_P  = 2,
    MPEG_PICTURE_CODING_B  = 3,
};

/* 在字节流中查找下一个 MPEG start code（0x000001xx） */
static const uint8_t *next_mpg_start_code(const uint8_t *data, size_t size)
{
    if (size < 4) {
        return NULL;
    }
    for (size_t i = 0; i < size - 3; i++) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 &&
            data[i + 2] == 0x01) {
            return &data[i];
        }
    }
    return NULL;
}

bool usm_mpeg_is_keyframe(const uint8_t *frame_data, size_t frame_size)
{
    if (frame_data == NULL || frame_size < 8) {
        return false;
    }

    /* MPEG 视频流从 start code 0x000001xx 开始 */
    if (frame_data[0] != 0x00 || frame_data[1] != 0x00 ||
        frame_data[2] != 0x01) {
        return false;
    }

    /* 遍历所有 start code 寻找 picture 头 */
    size_t offset = 0;
    while (offset + 4 <= frame_size) {
        const uint8_t *sc = next_mpg_start_code(
            frame_data + offset, frame_size - offset);
        if (sc == NULL) {
            break;
        }

        offset = (size_t)(sc - frame_data);
        const uint8_t sc_type = frame_data[offset + 3];

        if (sc_type == MPEG_PICTURE_START && offset + 7 <= frame_size) {
            /* picture_header: start_code(4) + temporal_ref(10) + picture_coding_type(3) = 17 bits
             * temporal_ref 在 offset+4 的高 10 位
             * picture_coding_type 在 offset+5 的低 3 位 */
            const uint8_t pct = (frame_data[offset + 5] >> 3) & 0x07;
            return pct == MPEG_PICTURE_CODING_I;
        }

        if (sc_type == MPEG_SEQUENCE_END ||
            sc_type == MPEG_GOP_START) {
            /* 如果先遇到序列结束，说明没有更多帧数据 */
            if (sc_type == MPEG_SEQUENCE_END) {
                return false;
            }
        }

        offset += 4;
    }

    /* 如果只看到 sequence_header 和 extension 而没有 picture，当作配置包，视为关键帧 */
    return true;
}

bool usm_mpeg_looks_valid(const uint8_t *data, size_t size)
{
    if (data == NULL || size < 4) {
        return false;
    }

    /* MPEG-1/2 字节流必须以 start code 0x000001 开头 */
    if (data[0] != 0x00 || data[1] != 0x00 || data[2] != 0x01) {
        return false;
    }

    const uint8_t sc_type = data[3];
    /* 有效的起始 start code: sequence_header(0xb3), GOP(0xb8), picture(0x00) */
    if (sc_type != MPEG_SEQUENCE_HEADER &&
        sc_type != MPEG_GOP_START &&
        sc_type != MPEG_PICTURE_START &&
        sc_type != MPEG_EXTENSION_START) {
        return false;
    }

    return true;
}

/* MPEG-1/2 帧率表（frame_rate_code → {num, den}） */
static const uint32_t mpeg_frame_rates[16][2] = {
    {0, 1},                      /* 0: forbidden */
    {24000, 1001},               /* 1: 23.976 */
    {24, 1},                     /* 2: 24 */
    {25, 1},                     /* 3: 25 (PAL) */
    {30000, 1001},               /* 4: 29.97 */
    {30, 1},                     /* 5: 30 */
    {50, 1},                     /* 6: 50 */
    {60000, 1001},               /* 7: 59.94 */
    {60, 1},                     /* 8: 60 */
};

bool usm_mpeg_parse_seq_dimensions(const uint8_t *data, size_t size,
                                   uint32_t *width, uint32_t *height,
                                   uint32_t *frame_rate_num,
                                   uint32_t *frame_rate_den)
{
    if (data == NULL || size < 8 || width == NULL || height == NULL) {
        return false;
    }

    /* 在数据中搜索 sequence_header (0x000001B3) */
    const uint8_t *seq = NULL;
    for (size_t i = 0; i + 4 <= size; i++) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 &&
            data[i + 2] == 0x01 && data[i + 3] == MPEG_SEQUENCE_HEADER) {
            seq = data + i;
            break;
        }
    }
    if (seq == NULL) {
        return false;
    }

    const size_t seq_offset = (size_t)(seq - data);
    if (seq_offset + 8 > size) {
        return false;
    }

    /* horizontal_size(12): bits [4:15] from start of sequence_header */
    *width = ((uint32_t)(seq[4] & 0xff) << 4) | ((uint32_t)(seq[5] >> 4) & 0x0f);
    /* vertical_size(12): bits [16:27] */
    *height = ((uint32_t)(seq[5] & 0x0f) << 8) | (uint32_t)(seq[6] & 0xff);

    if (*width == 0 || *height == 0 || *width > 8192 || *height > 8192) {
        return false;
    }

    /* aspect_ratio(4) + frame_rate_code(4) at byte 7 */
    if (seq_offset + 8 > size) {
        return true;
    }
    const uint8_t frame_rate_code = seq[7] & 0x0f;

    if (frame_rate_num != NULL && frame_rate_den != NULL) {
        if (frame_rate_code > 0 && frame_rate_code <= 8) {
            *frame_rate_num = mpeg_frame_rates[frame_rate_code][0];
            *frame_rate_den = mpeg_frame_rates[frame_rate_code][1];
        } else {
            *frame_rate_num = 30;
            *frame_rate_den = 1;
        }
    }

    return true;
}
