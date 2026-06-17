#ifndef VLC_USM_VIDEO_COMMON_H
#define VLC_USM_VIDEO_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum usm_video_codec {
    USM_VIDEO_CODEC_UNKNOWN = 0,
    USM_VIDEO_CODEC_VP9,
    USM_VIDEO_CODEC_H264,
    USM_VIDEO_CODEC_MPEG1,
} usm_video_codec_t;

const char *usm_video_codec_name(usm_video_codec_t codec);

/* 通用关键帧检测：根据编解码器类型分发到对应的检测函数 */
bool usm_video_is_keyframe(usm_video_codec_t codec,
                           const uint8_t *frame_data, size_t frame_size);

/* 验证帧数据对于给定编解码器是否看起来有效（用于密钥探测） */
bool usm_video_frame_looks_valid(usm_video_codec_t codec,
                                 const uint8_t *frame_data, size_t frame_size);

#endif
