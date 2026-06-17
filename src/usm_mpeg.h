#ifndef VLC_USM_MPEG_H
#define VLC_USM_MPEG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 检测 MPEG-1/2 帧是否为 I 帧（关键帧） */
bool usm_mpeg_is_keyframe(const uint8_t *frame_data, size_t frame_size);

/* 验证数据是否看起来像有效的 MPEG-1/2 视频流 */
bool usm_mpeg_looks_valid(const uint8_t *data, size_t size);

/* 从 MPEG sequence_header 中解析视频参数 */
bool usm_mpeg_parse_seq_dimensions(const uint8_t *data, size_t size,
                                   uint32_t *width, uint32_t *height,
                                   uint32_t *frame_rate_num,
                                   uint32_t *frame_rate_den);

#endif
